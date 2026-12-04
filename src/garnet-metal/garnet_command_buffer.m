/*
 * garnet_command_buffer.m - Production RDNA4CommandBuffer ObjC ABI shell over
 * core/gm_command_sched: real VkCommandBuffer allocation/begin/end/submit/wait,
 * 4-deep bounded FIFO submission, CB-scoped Managed dirty upload filtering,
 * bounded shared-event waits, O(1) buffer-only residency checks, read-only NoCopy
 * writeback refusal, real IOSurface copy-back & publication, scheduled/completed
 * handlers, and deferred framebuffer/renderpass/query-pool/descriptor-pool reclamation.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_sparse_internal.h"
#include <IOSurface/IOSurface.h>
#include <time.h>

#ifdef GARNET_METAL_MODULAR_BUILD
GARNET_INTERNAL_EXTERN void rdna4_vram_pressure_tick(uint64_t completedSerial, uint64_t nowNs, BOOL emergencyOom);
#endif

/* Release the _MTLCommandQueue semaphore permit acquired in -[_MTLCommandBuffer initWithQueue:...]
 * so workloads committing >64 command buffers before autorelease drain do not deadlock. */
static inline void gm_cb_signal_available(id cb) {
    static SEL s_sigSel = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        s_sigSel = NSSelectorFromString(@"signalCommandBufferAvailable");
    });
    if (cb && s_sigSel && [cb respondsToSelector:s_sigSel]) {
        ((void (*)(id, SEL))objc_msgSend)(cb, s_sigSel);
    }
}

GARNET_INTERNAL BOOL rdna4_ios_writeback_ex(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync) {
    if (!t) return YES;
    RDNA4Texture *root = t;
    while (root && root->_parentTex) root = root->_parentTex;
    if (rdna4nc_drop_write(t->_hostReadOnly ? 1 : 0)) {
        return NO;
    }
    if (![t rdna4IsIOS]) {
        RDNA4Texture *bt = root ?: t;
        if (!forceSync && !bt->_gpuDirty && !t->_gpuDirty) {
            return YES;
        }
        VkBuffer parentVk = bt->_parentBuf ? [bt->_parentBuf vkBuffer] : VK_NULL_HANDLE;
        if (!bt->_parentBuf || [bt rdna4IsTexel] || cmd == VK_NULL_HANDLE ||
            bt->_img == VK_NULL_HANDLE || parentVk == VK_NULL_HANDLE ||
            bt->_bufOff >= bt->_parentBuf->_len || !RDNA4R.ok) {
            return YES;
        }
        [bt->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
        parentVk = [bt->_parentBuf vkBuffer];
        const RDNA4Fmt *bf = rdna4_fmt(bt->_pf);
        uint32_t bbpp = (bf && bf->bpp) ? bf->bpp : 4u;
        uint32_t browPixels = (bt->_bufBpr >= bt->_w * bbpp) ? (uint32_t)(bt->_bufBpr / bbpp) : (uint32_t)bt->_w;
        VkImageLayout srcLay = rdna4_use_layout(bt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        rdna4_tex_to(cmd, bt, srcLay);
        VkBufferImageCopy bbic = {
            .bufferOffset = (VkDeviceSize)bt->_bufOff,
            .bufferRowLength = browPixels,
            .bufferImageHeight = (uint32_t)(bt->_h ?: 1u),
            .imageSubresource = {
                .aspectMask = bf ? bf->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0u,
                .baseArrayLayer = 0u,
                .layerCount = 1u,
            },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { (uint32_t)(bt->_w ?: 1u), (uint32_t)(bt->_h ?: 1u), 1u },
        };
        if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
            RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, bt->_img, srcLay,
                                                       parentVk, 1u, &bbic);
        }
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
            VkMemoryBarrier postMb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                 VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT |
                                 VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                                 VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
            };
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                VK_PIPELINE_STAGE_HOST_BIT,
                0u, 1u, &postMb, 0u, NULL, 0u, NULL);
        } else {
            gm_emit_transfer_to_host_barrier(cmd);
        }
        rdna4_tex_to(cmd, bt, rdna4_use_layout(bt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
        bt->_gpuDirty = NO;
        t->_gpuDirty = NO;
        return YES;
    }
    if ([t rdna4IOSLinear]) return YES;
    if (cmd == VK_NULL_HANDLE || t->_img == VK_NULL_HANDLE || !RDNA4R.ok) return YES;
    if (!t->_iosStaging || t->_iosStaging->_buf == VK_NULL_HANDLE) return YES;

    const RDNA4Fmt *f = rdna4_fmt(t->_pf);
    uint32_t bpp = (f && f->bpp) ? f->bpp : 4u;
    uint32_t rowPixels = t->_iosBpr ? (uint32_t)(t->_iosBpr / bpp) : (uint32_t)t->_w;
    VkImageLayout srcLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    rdna4_tex_to(cmd, t, srcLay);
    VkBufferImageCopy bic = {
        .bufferOffset = 0u,
        .bufferRowLength = rowPixels,
        .bufferImageHeight = (uint32_t)t->_h,
        .imageSubresource = {
            .aspectMask = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = 0u,
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { (uint32_t)(t->_w ?: 1), (uint32_t)(t->_h ?: 1), 1u },
    };
    if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
        RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, t->_img, srcLay,
                                                   t->_iosStaging->_buf, 1u, &bic);
    }
    gm_emit_transfer_to_host_barrier(cmd);
    rdna4_tex_to(cmd, t, rdna4_use_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
    return YES;
}

static void gm_cb_publish_iosurfaces(NSArray *iow) {
    for (RDNA4Texture *t in iow) {
        if (!t || !t->_ios || [t rdna4IOSLinear]) continue;
        if (!t->_iosStaging || !t->_iosStaging->_ptr) continue;
        if (IOSurfaceLock(t->_ios, 0, NULL) == kIOReturnSuccess) {
            size_t np = IOSurfaceGetPlaneCount(t->_ios);
            BOOL multi = (np > 0u && t->_iosPlane < np);
            void *dst = multi ? IOSurfaceGetBaseAddressOfPlane(t->_ios, t->_iosPlane)
                              : IOSurfaceGetBaseAddress(t->_ios);
            size_t bpr = multi ? IOSurfaceGetBytesPerRowOfPlane(t->_ios, t->_iosPlane)
                               : IOSurfaceGetBytesPerRow(t->_ios);
            size_t h = multi ? IOSurfaceGetHeightOfPlane(t->_ios, t->_iosPlane)
                             : IOSurfaceGetHeight(t->_ios);
            size_t copyBytes = bpr * h;
            if (dst && copyBytes && copyBytes <= t->_iosStaging->_len) {
                memcpy(dst, t->_iosStaging->_ptr, copyBytes);
            }
            IOSurfaceUnlock(t->_ios, 0, NULL);
            t->_iosLastSeed = IOSurfaceGetSeed(t->_ios);
            t->_gpuDirty = NO;
        }
    }
}

/* Lightweight _MTLCommandQueue shell for Metal 4 command buffers so
 * -[_MTLCommandBuffer initWithQueue:retainedReferences:] receives a valid
 * queue without allocating Vulkan command pools. */
@interface RDNA4MTL4SuperQueue : _MTLCommandQueue {
    id _m4dev;
}
- (instancetype)initWithMetal4Device:(id)dev;
@end

@implementation RDNA4MTL4SuperQueue
- (instancetype)initWithMetal4Device:(id)dev {
    if (!dev) return nil;
    Class qdCls = NSClassFromString(@"MTLCommandQueueDescriptor");
    id qd = qdCls ? [qdCls new] : nil;
    if (qd) {
        [qd setValue:@1 forKey:@"maxCommandBufferCount"];
        self = [super initWithDevice:dev descriptor:qd];
    } else {
        self = [super initWithDevice:dev];
    }
    if (!self) return nil;
    _m4dev = dev;
    return self;
}
- (id)device { return _m4dev; }
@end

@implementation RDNA4CommandBuffer

+ (void)load {
    const char *n[] = { "MTLCommandBuffer", "MTLCommandBufferSPI" };
    rdna4_add_protocols(self, n, 2u, "RDNA4CommandBuffer");
}

- (instancetype)initWithQueue:(RDNA4CommandQueue *)q retainedReferences:(BOOL)retained {
    self = [super initWithQueue:q retainedReferences:retained];
    if (!self) return nil;
    _q = q;
    _dev = q ? [q device] : nil;
    _retainedRefs = retained;
    _iow = [NSMutableArray array];
    _retained = [NSMutableArray array];
    _scheduledHandlers = [NSMutableArray array];
    _completedHandlers = [NSMutableArray array];
    _presentDrawables = [NSMutableArray array];
    _pendingEventSignals = [NSMutableArray array];
    _pendingEventWaits = [NSMutableArray array];
    _pendingSyncDemote = [NSMutableArray array];
    pthread_mutex_init(&_retireMu, NULL);
    _deferredFbs = [NSMutableArray array];
    _deferredRps = [NSMutableArray array];
    _deferredQueryPools = [NSMutableArray array];
    _residencySnaps = [NSMutableArray array];
    _extraSegCmds = [NSMutableArray array];
    _extraSegPools = [NSMutableArray array];
    gm_cb_seg_queue_init(&_segQueue);
    gm_cb_state_init(&_core, rdna4_resource_uid(NULL), VK_NULL_HANDLE);
    gm_bytes_ring_init(&_bytesRing, RDNA4R.bytesPool.initialized ? &RDNA4R.bytesPool : NULL);
    if (q) {
        NSArray<RDNA4ResidencySnapshot *> *snaps = [q rdna4ResidencySnapshots];
        for (RDNA4ResidencySnapshot *s in snaps) {
            [_residencySnaps addObject:s];
            gm_residency_attach_to_cb(&s->_core, &_core);
        }
    }
    return self;
}

- (instancetype)initWithQueue:(RDNA4CommandQueue *)q {
    return [self initWithQueue:q retainedReferences:YES];
}

- (void)dealloc {
    [self rdna4PoolDone];
    gm_cb_seg_queue_destroy(&_segQueue);
    gm_cb_state_destroy(&_core);
    pthread_mutex_destroy(&_retireMu);
}

- (id)device { return _dev; }
- (id)commandQueue { return _q; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (BOOL)retainedReferences { return _retainedRefs; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(NSUInteger)opts { _protectionOptions = opts; }
- (VkCommandBuffer)vk {
    if (!_committed && !_ended && !_recording && _vk == VK_NULL_HANDLE) {
        (void)[self rdna4EnsureRecording];
    }
    return _vk;
}
- (NSError *)error { return _encErr; }
- (MTLCommandBufferStatus)status { return (MTLCommandBufferStatus)_core.status; }
- (CFTimeInterval)kernelStartTime { return _kernelStart; }
- (CFTimeInterval)kernelEndTime { return _kernelEnd; }
- (CFTimeInterval)GPUStartTime { return _gpuStart; }
- (CFTimeInterval)GPUEndTime { return _gpuEnd; }

- (BOOL)rdna4EnsureRecording {
    if (_encErr) return NO;
    if (_recording && _vk != VK_NULL_HANDLE) return YES;
    if (!_q || !RDNA4R.ok) return NO;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = [_q rdna4AllocCmdFromPool:&pool];
    if (cmd == VK_NULL_HANDLE) {
        [self rdna4Fail:rdna4_err(49, @"failed to allocate VkCommandBuffer")];
        return NO;
    }
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (RDNA4R.coreDev.vk.begin_command_buffer &&
        RDNA4R.coreDev.vk.begin_command_buffer(cmd, &bi) != VK_SUCCESS) {
        [_q rdna4FreeCmd:cmd pool:pool];
        [self rdna4Fail:rdna4_err(49, @"vkBeginCommandBuffer failed")];
        return NO;
    }
    _vk = cmd;
    _pool = pool;
    _core.vk_cmd = cmd;
    _recording = YES;
    return YES;
}

- (BOOL)rdna4QueuePM4IB:(const uint32_t *)ibDw length:(uint32_t)lenDw
                   hwIp:(uint32_t)hwIp ctxId:(uint32_t)ctxId isKgq:(BOOL)isKgq {
    if (!ibDw || lenDw == 0u || _encErr || _eventSegments.count > 0u) return NO;
    /* If prior RADV commands were recorded into _vk, close that RADV sub-CB into an
     * ordered segment so [cb commit] executes RADV -> wait -> PM4 -> wait -> RADV strictly
     * in Metal encoder order (and an uncommitted CB executes nothing on the GPU). */
    if (_recording && _vk != VK_NULL_HANDLE) {
        if (RDNA4R.ok && RDNA4R.coreDev.vk.end_command_buffer) {
            VkResult er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
            if (er != VK_SUCCESS) {
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer split failed: %d", er])];
                return NO;
            }
        }
        if (!gm_cb_seg_push_radv(&_segQueue, _vk)) {
            [self rdna4Fail:rdna4_err(52, @"failed to enqueue RADV command segment")];
            return NO;
        }
        [_extraSegCmds addObject:[NSValue valueWithPointer:(void *)(uintptr_t)_vk]];
        [_extraSegPools addObject:[NSValue valueWithPointer:(void *)(uintptr_t)_pool]];
        _vk = VK_NULL_HANDLE;
        _pool = VK_NULL_HANDLE;
        _core.vk_cmd = VK_NULL_HANDLE;
        _recording = NO;
        _ended = NO;
        _dbRingsBound = NO;
    }
    return gm_cb_seg_push_pm4(&_segQueue, ibDw, lenDw, hwIp, ctxId, isKgq ? true : false) ? YES : NO;
}

- (void)rdna4DeferFramebuffer:(VkFramebuffer)fb renderPass:(VkRenderPass)rp {
    if (fb != VK_NULL_HANDLE) [_deferredFbs addObject:[NSValue valueWithPointer:(void *)(uintptr_t)fb]];
    if (rp != VK_NULL_HANDLE) [_deferredRps addObject:[NSValue valueWithPointer:(void *)(uintptr_t)rp]];
}

- (void)rdna4DeferQueryPool:(VkQueryPool)qp {
    if (qp != VK_NULL_HANDLE) [_deferredQueryPools addObject:[NSValue valueWithPointer:(void *)(uintptr_t)qp]];
}

- (void)rdna4Fail:(id)err {
    if (!_encErr) {
        if ([err isKindOfClass:NSError.class]) _encErr = (NSError *)err;
        else if ([err isKindOfClass:NSString.class]) _encErr = rdna4_err(50, (NSString *)err);
        else _encErr = rdna4_err(50, @"command buffer failed");
    }
    gm_cb_fail(&_core, (int)_encErr.code);
}

- (void)rdna4Retain:(id)obj {
    if (obj) [_retained addObject:obj];
}

- (void)rdna4UseResource:(id)resource usage:(NSUInteger)usage {
    (void)usage;
    if (!resource) return;
    [self rdna4Retain:resource];
    if ([resource isKindOfClass:RDNA4Buffer.class]) {
        [self rdna4TouchManaged:(RDNA4Buffer *)resource];
    } else if ([resource isKindOfClass:NSClassFromString(@"RDNA4IntersectionFunctionTable")] ||
               [resource isKindOfClass:NSClassFromString(@"RDNA4VisibleFunctionTable")]) {
        [self rdna4MarkIndirectArgbufOrRT];
    } else if ([resource respondsToSelector:@selector(rdna4CurrentPrimData)]) {
        id prim = [resource performSelector:@selector(rdna4CurrentPrimData)];
        if (prim) [self rdna4Retain:prim];
    }
}

- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    if (![residencySet isKindOfClass:RDNA4ResidencySet.class]) return;
    RDNA4ResidencySnapshot *snap = [(RDNA4ResidencySet *)residencySet rdna4Snapshot];
    if (snap) {
        [_residencySnaps addObject:snap];
        gm_residency_attach_to_cb(&snap->_core, &_core);
    }
}

- (void)useResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self useResidencySet:residencySets[i]];
}

- (RDNA4Buffer *)rdna4BindStageRTPrimTable:(RDNA4ResourceBindings *)p rtSlots:(const RDNA4RTStageSlots *)rtSlots {
    if (!p || !p->rtPrimDataTable) return nil;
    rdna4rt_stage_prim_table_t tbl;
    memset(&tbl, 0, sizeof(tbl));
    if (!rdna4_rt_fill_stage_prim_table(self, _dev, rtSlots, &tbl)) return nil;
    RDNA4Buffer *buf = nil;
    NSUInteger off = 0;
    if (![self rdna4Bytes:&tbl length:sizeof(tbl) buffer:&buf offset:&off]) return nil;
    return buf;
}

- (void)rdna4BindStageRTPrimTable:(RDNA4ResourceBindings *)p {
    (void)[self rdna4BindStageRTPrimTable:p rtSlots:NULL];
}

static void gm_cf_release_bytes_chunk_tag(void *tag) {
    if (tag) CFRelease((CFTypeRef)tag);
}

- (BOOL)rdna4Bytes:(const void *)bytes length:(NSUInteger)len buffer:(RDNA4Buffer * __strong *)bufOut offset:(NSUInteger *)offOut {
    if (bufOut) *bufOut = nil;
    if (offOut) *offOut = 0;
    if (!bytes || !len || !_dev) return NO;

    /* Fast path: sub-allocate 256-byte-aligned slice from per-CB staging ring (<= 4096 B). */
    if (len <= GM_BYTES_RING_INLINE_MAX && _bytesRing.pool) {
        uint64_t doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
        gm_bytes_slice_t slice;
        if (gm_bytes_ring_alloc(&_bytesRing, bytes, (uint64_t)len, doneSer, &slice) && slice.chunk) {
            if (!slice.chunk->user_tag) {
                RDNA4Buffer *wrap = [[RDNA4Buffer alloc] initWithDevice:_dev bytesRingChunk:slice.chunk];
                if (wrap) {
                    slice.chunk->user_tag = (void *)CFBridgingRetain(wrap);
                    slice.chunk->tag_dtor = gm_cf_release_bytes_chunk_tag;
                }
            }
            if (slice.chunk->user_tag) {
                if (bufOut) *bufOut = (__bridge RDNA4Buffer *)slice.chunk->user_tag;
                if (offOut) *offOut = (NSUInteger)slice.offset;
                return YES;
            }
        }
    }

    /* Fail-closed fallback for payloads > 4096 B or ring pool unavailability. */
    RDNA4Buffer *b = [[RDNA4Buffer alloc] initWithDevice:_dev length:len
                                                 options:MTLResourceStorageModeShared
                                                   bytes:bytes noCopy:NO readOnly:NO heap:nil];
    if (!b) return NO;
    [self rdna4Retain:b];
    if (bufOut) *bufOut = b;
    return YES;
}

- (void)rdna4TouchManaged:(RDNA4Buffer *)buf {
    if (buf && buf->_hasManaged) gm_cb_touch_managed(&_core, &buf->_managed);
}

- (void)rdna4MarkGlobalManagedDrain {
    gm_cb_mark_global_managed_drain(&_core);
}

- (void)rdna4MarkIndirectArgbufOrRT {
    gm_cb_mark_indirect_argbuf_or_rt(&_core);
}

/* O(1) check across attached residency snapshots: returns NO with ZERO heap alloc
 * and ZERO buffer scan when every attached residency set holds only RDNA4Buffers! */
- (BOOL)rdna4ResidencyNeedsPerDispatchScan {
    for (RDNA4ResidencySnapshot *snap in _residencySnaps) {
        if ([snap rdna4NeedsPerDispatchScan]) return YES;
    }
    return NO;
}

/* Only collects non-async textures and heaps when rdna4ResidencyNeedsPerDispatchScan is YES;
 * buffer-only residency sets return nil in O(1) without touching or scanning buffers. */
- (NSSet *)rdna4ResidencyDeclaredResources {
    if (![self rdna4ResidencyNeedsPerDispatchScan]) return nil;
    NSMutableSet *out = [NSMutableSet set];
    for (RDNA4ResidencySnapshot *snap in _residencySnaps) {
        if (snap->_nonAsyncTextures.count) [out addObjectsFromArray:snap->_nonAsyncTextures];
        if (snap->_heaps.count) [out addObjectsFromArray:snap->_heaps];
    }
    return out;
}

- (void)rdna4IOWritten:(RDNA4Texture *)t {
    if (!t) return;
    if (t->_isView && [t.rootResource isKindOfClass:RDNA4Texture.class]) {
        t = (RDNA4Texture *)t.rootResource;
    }
    if ([t rdna4IsIOS]) {
        _scheduleAfterPublish = YES;
        gm_cb_note_iosurface_write(&_core, [t rdna4IOSLinear] ? true : false);
    }
    if (![_iow containsObject:t]) [_iow addObject:t];
}

- (void)rdna4FlushEventWrites:(VkCommandBuffer)cmd {
    (void)cmd;
}

- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (block) [_scheduledHandlers addObject:[block copy]];
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (block) [_completedHandlers addObject:[block copy]];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable {
    if (drawable) [_presentDrawables addObject:drawable];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime {
    (void)presentationTime;
    [self presentDrawable:drawable];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    (void)duration;
    [self presentDrawable:drawable];
}

- (RDNA4CommandSegment *)rdna4EnsureEventSegment {
    if (!_eventSegments) {
        _eventSegments = [NSMutableArray array];
    }
    if (!_curSegment) {
        _curSegment = [RDNA4CommandSegment new];
        [_eventSegments addObject:_curSegment];
    }
    return _curSegment;
}

- (BOOL)rdna4SealCurrentEventSegment {
    if (!_curSegment) return YES;
    if (_recording && _vk != VK_NULL_HANDLE) {
        if (RDNA4R.ok && RDNA4R.coreDev.vk.end_command_buffer) {
            VkResult er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
            if (er != VK_SUCCESS) {
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer(event split) failed: %d", er])];
                return NO;
            }
        }
        _curSegment->_vk = _vk;
        _curSegment->_pool = _pool;
        _curSegment->ended = YES;
        _vk = VK_NULL_HANDLE;
        _pool = VK_NULL_HANDLE;
        _core.vk_cmd = VK_NULL_HANDLE;
        _recording = NO;
        _ended = NO;
        _dbRingsBound = NO;
    } else {
        _curSegment->ended = YES;
    }
    return YES;
}

/* Ordered mid-CB event segmentation: split RDNA4CommandSegments around encodeSignalEvent: /
 * encodeWaitForEvent: so intra-CB signal+wait and cross-queue waits never self-deadlock. */
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if (_committed || _ended) {
        [self rdna4Fail:@"encodeSignalEvent after the command buffer was finished"];
        return;
    }
    if (!rdna4_event_is_shared(event) && ![event conformsToProtocol:@protocol(MTLEvent)]) {
        [self rdna4Fail:@"encodeSignalEvent: the object is not a Metal event"];
        return;
    }
    [self rdna4Retain:event];
    RDNA4CommandSegment *seg = [self rdna4EnsureEventSegment];
    [seg->signals addObject:@[ event, @(value) ]];
    if (![self rdna4SealCurrentEventSegment]) return;
    _curSegment = [RDNA4CommandSegment new];
    [_eventSegments addObject:_curSegment];
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    unsigned int defaultMs = RDNA4R.timelineSync.capable ? 60000u : 5000u;
    [self encodeWaitForEvent:event value:value timeout:defaultMs];
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(unsigned int)timeoutMs {
    if (!event) return;
    if (_committed || _ended) {
        [self rdna4Fail:@"encodeWaitForEvent after the command buffer was finished"];
        return;
    }
    if (!rdna4_event_is_shared(event) && ![event conformsToProtocol:@protocol(MTLEvent)]) {
        [self rdna4Fail:@"encodeWaitForEvent: the object is not a Metal event"];
        return;
    }
    [self rdna4Retain:event];
    RDNA4CommandSegment *seg = [self rdna4EnsureEventSegment];
    BOOL hasPrior = (_recording && _vk != VK_NULL_HANDLE) || seg->signals.count > 0;
    if (hasPrior) {
        if (![self rdna4SealCurrentEventSegment]) return;
        _curSegment = [RDNA4CommandSegment new];
        [_eventSegments addObject:_curSegment];
        seg = _curSegment;
    }
    uint64_t timeoutNs = (timeoutMs > 0u) ? ((uint64_t)timeoutMs * UINT64_C(1000000)) : UINT64_C(5000000000);
    [seg->waits addObject:@[ event, @(value), @(timeoutNs) ]];
}

static dispatch_queue_t gm_cb_retire_queue(void) {
    static dispatch_queue_t g_retireQ = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_retireQ = dispatch_queue_create("org.garnet.metal.cb-retire", DISPATCH_QUEUE_SERIAL);
    });
    return g_retireQ;
}

- (void)enqueue {
    if (_core.status == GM_CB_STATUS_NOT_ENQUEUED) _core.status = GM_CB_STATUS_ENQUEUED;
}

- (void)rdna4WaitTimelineVal:(uint64_t)sigVal onComputeQueue:(BOOL)isCompute {
    if (!_q || !RDNA4R.ok) return;
    if (gm_vk_is_quarantined(&RDNA4R.coreDev)) return;
    /* Check global GPU hang flag on the RO WB seqno page without a syscall.
     * Do not compare gm_seqno_page_is_retired() against sigVal or _pser: RDNA4R.seqnoPage
     * tracks kernel ring seqnos for g_grntConn, whereas sigVal is a per-queue Vulkan timeline
     * counter submitted on RADV's separate kernel session. */
    if (RDNA4R.seqnoPage.attached) {
        bool hung = false, poisoned = false;
        if (gm_seqno_page_is_faulted(&RDNA4R.seqnoPage, &hung, &poisoned) && hung) {
            rdna4_quarantine(self, VK_ERROR_DEVICE_LOST);
            return;
        }
    }
    VkSemaphore sem = isCompute ? _q->_sched.compute_timeline : _q->_sched.gfx_timeline;
    if (sigVal && sem != VK_NULL_HANDLE && RDNA4R.coreDev.vk.wait_semaphores) {
        if (RDNA4R.coreDev.vk.get_semaphore_counter_value) {
            uint64_t curVal = 0ull;
            VkResult cr = RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, sem, &curVal);
            if (cr == VK_SUCCESS && curVal >= sigVal) return;
            if (cr == VK_ERROR_DEVICE_LOST) {
                rdna4_quarantine(self, cr);
                return;
            }
        }
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1u,
            .pSemaphores = &sem,
            .pValues = &sigVal,
        };
        VkResult wr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, UINT64_MAX);
        if (wr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(self, wr);
    } else if (RDNA4R.coreDev.vk.queue_wait_idle) {
        if (isCompute && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE) {
            rdna4_compute_qlock();
            RDNA4R.coreDev.vk.queue_wait_idle(RDNA4R.coreDev.compute_q);
            rdna4_compute_qunlock();
        } else {
            rdna4_qlock();
            RDNA4R.coreDev.vk.queue_wait_idle(RDNA4R.q);
            rdna4_qunlock();
        }
    }
}

- (void)rdna4WaitTimelineVal:(uint64_t)sigVal {
    [self rdna4WaitTimelineVal:sigVal onComputeQueue:_core.uses_compute_queue ? YES : NO];
}

- (BOOL)rdna4AwaitEventList:(NSArray *)waits {
    for (NSArray *wait in waits) {
        if (wait.count < 2) continue;
        id ev = wait[0];
        uint64_t target = [wait[1] unsignedLongLongValue];
        uint64_t timeoutNs = (wait.count >= 3) ? [wait[2] unsignedLongLongValue] : UINT64_C(5000000000);

        if (!rdna4_event_is_shared(ev)) {
            int prc = rdna4_event_wait_plain(ev, target, timeoutNs);
            if (prc > 0) continue;
            if (prc < 0) {
                [self rdna4Fail:rdna4_err(58, @"awaited event producer failed")];
            } else {
                RDNA4LOG_WARN("RDNA4CommandBuffer %p: timed out waiting for event >= %llu",
                              (__bridge void *)self, (unsigned long long)target);
                [self rdna4Fail:rdna4_err(57, @"timed out waiting for event")];
            }
            return NO;
        }

        /* ABI 2.0 fast path: kernel timeline syncobj + IRQ async Mach wake (zero polling). */
        gm_timeline_wait_rc_t trc = rdna4_event_await_timeline(ev, target, timeoutNs);
        if (trc == GM_TL_WAIT_SATISFIED) continue;
        if (trc == GM_TL_WAIT_POISONED) {
            [self rdna4Fail:rdna4_err(71, @"awaited shared event timeline poisoned")];
            return NO;
        }
        if (trc == GM_TL_WAIT_TIMEOUT) {
            RDNA4LOG_WARN("RDNA4CommandBuffer %p: kernel timeline timed out waiting for shared event >= %llu",
                          (__bridge void *)self, (unsigned long long)target);
            [self rdna4Fail:rdna4_err(71, @"timed out waiting for shared event")];
            return NO;
        }

        /* Fail-closed fallback when kernel timeline syncobj is unavailable. */
        uint64_t startNs = rdna4_now();
        for (;;) {
            if (rdna4_event_value(ev) >= target) break;
            if (rdna4_event_failed(ev, target)) {
                [self rdna4Fail:rdna4_err(71, @"awaited shared event failed")];
                return NO;
            }
            if (gm_vk_is_quarantined(&RDNA4R.coreDev)) {
                [self rdna4Fail:rdna4_err(71, @"device quarantined while waiting for shared event")];
                return NO;
            }
            if ((rdna4_now() - startNs) >= timeoutNs) {
                RDNA4LOG_WARN("RDNA4CommandBuffer %p: timed out waiting for shared event >= %llu",
                              (__bridge void *)self, (unsigned long long)target);
                [self rdna4Fail:rdna4_err(71, @"timed out waiting for shared event")];
                return NO;
            }
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 250000L };
            nanosleep(&ts, NULL);
        }
    }
    return YES;
}

- (void)rdna4FailAllEventSegmentSignalsFrom:(NSUInteger)startIdx {
    NSMutableArray *rem = [NSMutableArray array];
    for (NSUInteger i = startIdx; i < _eventSegments.count; ++i) {
        RDNA4CommandSegment *seg = _eventSegments[i];
        if (seg->signals.count) [rem addObjectsFromArray:seg->signals];
    }
    if (rem.count) rdna4_event_fail_signals(rem);
}

- (BOOL)rdna4SubmitAndWaitSingleCmd:(VkCommandBuffer)cmd {
    if (cmd == VK_NULL_HANDLE || !RDNA4R.ok) return YES;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->queue_submit || !vk->create_fence || !vk->wait_for_fences || !vk->destroy_fence)
        return NO;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    if (vk->create_fence(RDNA4R.dev, &fci, NULL, &fence) != VK_SUCCESS || fence == VK_NULL_HANDLE)
        return NO;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
    };
    rdna4_qlock();
    VkResult sr = vk->queue_submit(RDNA4R.q, 1u, &si, fence);
    rdna4_qunlock();
    if (sr != VK_SUCCESS) {
        vk->destroy_fence(RDNA4R.dev, fence, NULL);
        if (sr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(self, sr);
        return NO;
    }
    VkResult wr = vk->wait_for_fences(RDNA4R.dev, 1u, &fence, VK_TRUE, UINT64_C(10000000000));
    if (wr == VK_SUCCESS) {
        vk->destroy_fence(RDNA4R.dev, fence, NULL);
        return YES;
    }
    if (wr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(self, wr);
    return NO;
}

- (void)rdna4ExecuteEventSegmentsAsync {
    if (_uploadVk != VK_NULL_HANDLE) {
        if (![self rdna4SubmitAndWaitSingleCmd:_uploadVk]) {
            [self rdna4Fail:rdna4_err(52, @"managed upload submit failed for event CB")];
            [self rdna4FailAllEventSegmentSignalsFrom:0];
            [self rdna4RetireCompleted];
            return;
        }
    }
    for (NSUInteger i = 0; i < _eventSegments.count; ++i) {
        RDNA4CommandSegment *seg = _eventSegments[i];
        if (seg->waits.count && ![self rdna4AwaitEventList:seg->waits]) {
            [self rdna4FailAllEventSegmentSignalsFrom:i];
            [self rdna4RetireCompleted];
            return;
        }
        if (seg->_vk != VK_NULL_HANDLE) {
            if (![self rdna4SubmitAndWaitSingleCmd:seg->_vk]) {
                [self rdna4Fail:rdna4_err(52, @"event segment GPU submit/wait failed")];
                [self rdna4FailAllEventSegmentSignalsFrom:i];
                [self rdna4RetireCompleted];
                return;
            }
        }
        for (NSArray *sig in seg->signals) {
            if (sig.count >= 2) rdna4_event_set_value(sig[0], [sig[1] unsignedLongLongValue]);
        }
        [seg->signals removeAllObjects];
    }
    _pser = atomic_fetch_add_explicit(&RDNA4P.core.submitted_serial, 1ull, memory_order_acq_rel) + 1ull;
    gm_hotpath_note_submit_serial(&RDNA4R.hotpathRouter, _pser);
    [self rdna4RetireCompleted];
}

typedef struct {
    RDNA4CommandBuffer *cb;
    gm_cmd_sched_t     *sched;
    VkFence             activeFence;
} gm_cb_radv_seg_ctx_t;

static uint64_t gm_cb_next_tl_val(void *ctx, bool is_compute) {
    gm_cb_radv_seg_ctx_t *sc = (gm_cb_radv_seg_ctx_t *)ctx;
    if (!sc || !sc->sched) return 0ull;
    return is_compute
        ? (atomic_fetch_add_explicit(&sc->sched->compute_signal_seq, 1ull, memory_order_acq_rel) + 1ull)
        : (atomic_fetch_add_explicit(&sc->sched->gfx_signal_seq, 1ull, memory_order_acq_rel) + 1ull);
}

static int gm_cb_submit_radv_seg_timeline(void *ctx,
                                          VkCommandBuffer cmd,
                                          const radv_darwin_timeline_dep_v1 *waits,
                                          uint32_t num_waits,
                                          uint64_t sig_val) {
    gm_cb_radv_seg_ctx_t *sc = (gm_cb_radv_seg_ctx_t *)ctx;
    if (!sc || !sc->sched || !RDNA4R.ok || cmd == VK_NULL_HANDLE || sig_val == 0ull) return -1;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->queue_submit || sc->sched->gfx_timeline == VK_NULL_HANDLE) return -1;
    if (num_waits > RADV_DARWIN_PM4_MAX_DEPS) return -1;

    VkSemaphore waitSems[RADV_DARWIN_PM4_MAX_DEPS];
    uint64_t waitVals[RADV_DARWIN_PM4_MAX_DEPS];
    VkPipelineStageFlags waitStages[RADV_DARWIN_PM4_MAX_DEPS];
    uint32_t nw = 0u;
    for (uint32_t i = 0u; i < num_waits; ++i) {
        VkSemaphore wsem = VK_NULL_HANDLE;
        if (waits[i].syncobj_handle == sc->sched->compute_tl_khandle) {
            wsem = sc->sched->compute_timeline;
        } else if (waits[i].syncobj_handle == sc->sched->gfx_tl_khandle) {
            wsem = sc->sched->gfx_timeline;
        }
        if (wsem == VK_NULL_HANDLE) return -1;
        waitSems[nw] = wsem;
        waitVals[nw] = waits[i].value;
        waitStages[nw] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        nw++;
    }

    VkSemaphore sigSem = sc->sched->gfx_timeline;
    VkTimelineSemaphoreSubmitInfo tsi = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = nw,
        .pWaitSemaphoreValues = nw ? waitVals : NULL,
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &sig_val,
    };
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &tsi,
        .waitSemaphoreCount = nw,
        .pWaitSemaphores = nw ? waitSems : NULL,
        .pWaitDstStageMask = nw ? waitStages : NULL,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &sigSem,
    };
    gm_mutex_lock(&RDNA4R.coreDev.queue_mu);
    VkResult sr = vk->queue_submit(RDNA4R.coreDev.gfx_q, 1u, &si, VK_NULL_HANDLE);
    gm_mutex_unlock(&RDNA4R.coreDev.queue_mu);
    return (sr == VK_SUCCESS) ? 0 : -1;
}

static int gm_cb_submit_radv_seg(void *ctx, VkCommandBuffer cmd, uint64_t *out_wait_token) {
    gm_cb_radv_seg_ctx_t *sc = (gm_cb_radv_seg_ctx_t *)ctx;
    if (!sc || !RDNA4R.ok || cmd == VK_NULL_HANDLE) return -1;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_fence || !vk->queue_submit) return -1;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    if (vk->create_fence(RDNA4R.dev, &fci, NULL, &fence) != VK_SUCCESS || fence == VK_NULL_HANDLE)
        return -1;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
    };
    gm_mutex_lock(&RDNA4R.coreDev.queue_mu);
    VkResult sr = vk->queue_submit(RDNA4R.coreDev.gfx_q, 1u, &si, fence);
    gm_mutex_unlock(&RDNA4R.coreDev.queue_mu);
    if (sr != VK_SUCCESS) {
        if (vk->destroy_fence) vk->destroy_fence(RDNA4R.dev, fence, NULL);
        return -1;
    }
    sc->activeFence = fence;
    if (out_wait_token) *out_wait_token = (uint64_t)(uintptr_t)fence;
    return 0;
}

static int gm_cb_wait_radv_seg(void *ctx, uint64_t wait_token) {
    gm_cb_radv_seg_ctx_t *sc = (gm_cb_radv_seg_ctx_t *)ctx;
    VkFence fence = (VkFence)(uintptr_t)wait_token;
    if (!RDNA4R.ok || fence == VK_NULL_HANDLE) return 0;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    VkResult wr = VK_SUCCESS;
    if (vk->wait_for_fences) {
        wr = vk->wait_for_fences(RDNA4R.dev, 1u, &fence, VK_TRUE, UINT64_C(5000000000));
    }
    if (vk->destroy_fence) vk->destroy_fence(RDNA4R.dev, fence, NULL);
    if (sc && sc->activeFence == fence) sc->activeFence = VK_NULL_HANDLE;
    return (wr == VK_SUCCESS) ? 0 : -1;
}

- (BOOL)rdna4Finish:(NSError **)err {
    if (_committed) return _encErr == nil;
    _committed = YES;
    _kernelStart = (double)rdna4_now() * 1e-9;

    [self rdna4FlushEventWrites:_vk];
    if (_encErr) {
        if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
        rdna4_event_fail_signals(_pendingEventSignals);
        gm_cb_signal_available(self);
        if (err) *err = _encErr;
        return NO;
    }
    if (_eventSegments.count == 0u && _pendingEventWaits.count && ![self rdna4AwaitEventList:_pendingEventWaits]) {
        rdna4_event_fail_signals(_pendingEventSignals);
        gm_cb_signal_available(self);
        if (err) *err = _encErr;
        return NO;
    }
    for (RDNA4Texture *t in _iow) {
        if (!rdna4_ios_writeback_ex(_vk, t, [t rdna4IsIOS])) {
            [self rdna4Fail:rdna4_err(51, @"read-only NoCopy IOSurface writeback refused")];
        }
    }
    if (_encErr) {
        if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
        rdna4_event_fail_signals(_pendingEventSignals);
        gm_cb_signal_available(self);
        if (err) *err = _encErr;
        return NO;
    }

    if (_q && RDNA4R.ok) {
        /* Dedicated upload command buffer when any dual-copy Managed buffer has dirty ranges,
         * keeping managed_init_cmd strictly distinct from _core.vk_cmd. */
        if (atomic_load_explicit(&RDNA4R.managedMgr.any_dirty_count, memory_order_acquire) > 0u) {
            VkCommandPool upPool = VK_NULL_HANDLE;
            VkCommandBuffer upCmd = [_q rdna4AllocCmdFromPool:&upPool];
            if (upCmd != VK_NULL_HANDLE) {
                VkCommandBufferBeginInfo bi = {
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                };
                if (!RDNA4R.coreDev.vk.begin_command_buffer ||
                    RDNA4R.coreDev.vk.begin_command_buffer(upCmd, &bi) == VK_SUCCESS) {
                    uint32_t nup = gm_cmd_sched_prepare_managed_uploads(&_q->_sched, &_core, upCmd);
                    if (RDNA4R.coreDev.vk.end_command_buffer) {
                        (void)RDNA4R.coreDev.vk.end_command_buffer(upCmd);
                    }
                    if (nup > 0u) {
                        _uploadVk = upCmd;
                        _uploadPool = upPool;
                    } else {
                        [_q rdna4FreeCmd:upCmd pool:upPool];
                    }
                } else {
                    [_q rdna4FreeCmd:upCmd pool:upPool];
                }
            }
        }

        if (_eventSegments.count > 0u) {
            if (![self rdna4SealCurrentEventSegment]) {
                [self rdna4FailAllEventSegmentSignalsFrom:0];
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            _ended = YES;
            _kernelEnd = (double)rdna4_now() * 1e-9;
            if (_kernelEnd < _kernelStart) _kernelEnd = _kernelStart;
            _gpuStart = (_kernelEnd > 0.0) ? _kernelEnd : 1e-6;
            _retireDoneSem = dispatch_semaphore_create(0);
            _asyncCommitted = YES;
            if (!_scheduleAfterPublish) {
                for (MTLCommandBufferHandler h in _scheduledHandlers) h((id<MTLCommandBuffer>)self);
                [_scheduledHandlers removeAllObjects];
            }
            dispatch_queue_t eq = _q->_eventExecQueue ?: gm_cb_retire_queue();
            dispatch_async(eq, ^{
                [self rdna4ExecuteEventSegmentsAsync];
            });
            return YES;
        }

        if (_segQueue.has_pm4) {
            /* Mixed or pure-PM4 CB: execute RADV uploads, pre-PM4 RADV segments, PM4 IBs,
             * and post-PM4 RADV segments strictly in recorded Metal encoder order at commit time.
             * When kernel timeline syncobj export is available, chain RADV <-> PM4 on GPU with 0 CPU waits. */
            const BOOL useGpuTl =
                gm_cmd_sched_has_gpu_timeline_bridge(&_q->_sched) &&
                (RDNA4R.hotpathRouter.submit_ops.submit_ib_timeline_fn != NULL);
            gm_cb_radv_seg_ctx_t segCtx = {
                .cb = self,
                .sched = &_q->_sched,
                .activeFence = VK_NULL_HANDLE,
            };
            if (_uploadVk != VK_NULL_HANDLE) {
                if (useGpuTl) {
                    if (!gm_cb_seg_prepend_radv(&_segQueue, _uploadVk)) {
                        [self rdna4Fail:rdna4_err(52, @"failed to enqueue managed upload before PM4")];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                } else {
                    uint64_t upTok = 0ull;
                    if (gm_cb_submit_radv_seg(&segCtx, _uploadVk, &upTok) != 0 ||
                        gm_cb_wait_radv_seg(&segCtx, upTok) != 0) {
                        [self rdna4Fail:rdna4_err(52, @"managed upload submit before PM4 failed")];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                }
            }
            if (_recording && !_ended && _vk != VK_NULL_HANDLE) {
                if (RDNA4R.coreDev.vk.end_command_buffer) {
                    VkResult er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
                    if (er != VK_SUCCESS) {
                        [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer failed: %d", er])];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                }
                if (!gm_cb_seg_push_radv(&_segQueue, _vk)) {
                    [self rdna4Fail:rdna4_err(52, @"failed to enqueue trailing RADV segment")];
                    rdna4_event_fail_signals(_pendingEventSignals);
                    gm_cb_signal_available(self);
                    if (err) *err = _encErr;
                    return NO;
                }
                [_extraSegCmds addObject:[NSValue valueWithPointer:(void *)(uintptr_t)_vk]];
                [_extraSegPools addObject:[NSValue valueWithPointer:(void *)(uintptr_t)_pool]];
                _vk = VK_NULL_HANDLE;
                _pool = VK_NULL_HANDLE;
                _core.vk_cmd = VK_NULL_HANDLE;
                _recording = NO;
                _ended = YES;
            }
            gm_cb_seg_radv_ops_t radvOps;
            memset(&radvOps, 0, sizeof(radvOps));
            radvOps.ctx = &segCtx;
            radvOps.submit_radv_seg_fn = gm_cb_submit_radv_seg;
            radvOps.wait_radv_seg_fn = gm_cb_wait_radv_seg;
            if (useGpuTl) {
                radvOps.gfx_tl_khandle = _q->_sched.gfx_tl_khandle;
                radvOps.compute_tl_khandle = _q->_sched.compute_tl_khandle;
                radvOps.initial_gfx_wait_val = atomic_load_explicit(&_q->_sched.gfx_signal_seq, memory_order_acquire);
                radvOps.initial_compute_wait_val = atomic_load_explicit(&_q->_sched.compute_signal_seq, memory_order_acquire);
                radvOps.next_tl_val_fn = gm_cb_next_tl_val;
                radvOps.submit_radv_seg_timeline_fn = gm_cb_submit_radv_seg_timeline;
            }
            gm_pm4_status_t qst = gm_cb_seg_queue_execute(
                &_segQueue, &RDNA4R.hotpathRouter, &radvOps, UINT64_C(5000000000));
            _tailRadvFence = segCtx.activeFence;
            if (qst != GM_PM4_OK) {
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"ordered PM4/RADV submit failed: %d", (int)qst])];
                rdna4_event_fail_signals(_pendingEventSignals);
                if (err) *err = _encErr;
                return NO;
            }
            _hasPm4Submit = YES;
            if (_segQueue.used_gpu_timeline && _segQueue.last_tl_valid) {
                _core.signal_val = _segQueue.last_tl_val;
                _core.uses_compute_queue = _segQueue.last_tl_is_compute;
                _pm4ComputeSeq = 0ull;
                _pm4WsSeq = 0ull;
                _pm4WsHwIp = RDNA4N_HW_IP_GFX;
            } else {
                _pm4ComputeSeq = _segQueue.last_pm4_seq[RDNA4N_HW_IP_COMPUTE];
                _pm4WsSeq = _segQueue.last_pm4_seq[RDNA4N_HW_IP_GFX];
                _pm4WsHwIp = RDNA4N_HW_IP_GFX;
            }
            _pser = atomic_fetch_add_explicit(&RDNA4P.core.submitted_serial, 1ull, memory_order_acq_rel) + 1ull;
            gm_hotpath_note_submit_serial(&RDNA4R.hotpathRouter, _pser);
        } else {
            if (_recording && !_ended && _vk != VK_NULL_HANDLE) {
                if (RDNA4R.coreDev.vk.end_command_buffer) {
                    VkResult er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
                    if (er != VK_SUCCESS) {
                        [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer failed: %d", er])];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                }
                _ended = YES;
            }

            /* Preserve Metal FIFO queue order against prior cross-queue GPU timeline work. */
            if (!_core.uses_compute_queue) {
                uint64_t compSeq = atomic_load_explicit(&_q->_sched.compute_signal_seq, memory_order_acquire);
                if (compSeq > _core.wait_compute_val) _core.wait_compute_val = compSeq;
            } else {
                uint64_t gfxSeq = atomic_load_explicit(&_q->_sched.gfx_signal_seq, memory_order_acquire);
                if (gfxSeq > _core.wait_gfx_val) _core.wait_gfx_val = gfxSeq;
            }

            VkResult r = gm_cmd_sched_submit(&_q->_sched, &_core);
            while (r == VK_NOT_READY) {
                /* Backpressure: snapshot oldest FIFO entry under sched_mu, wait on OLDEST's
                 * timeline (oldest->uses_compute_queue, NOT self's!), then pop if still head. */
                uint64_t oldestSig = 0ull;
                bool oldestCompute = false;
                if (gm_cmd_sched_peek_oldest(&_q->_sched, &oldestSig, &oldestCompute)) {
                    [self rdna4WaitTimelineVal:oldestSig onComputeQueue:oldestCompute ? YES : NO];
                    (void)gm_cmd_sched_complete_if_head(&_q->_sched, oldestSig, oldestCompute);
                } else {
                    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000L };
                    nanosleep(&ts, NULL);
                }
                r = gm_cmd_sched_submit(&_q->_sched, &_core);
            }
            if (r != VK_SUCCESS) {
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"submit failed: %d", r])];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            _pser = _core.submit_serial;
            gm_hotpath_note_submit_serial(&RDNA4R.hotpathRouter, _pser);
        }
    }

    _kernelEnd = (double)rdna4_now() * 1e-9;
    if (_kernelEnd < _kernelStart) _kernelEnd = _kernelStart;
    _gpuStart = (_kernelEnd > 0.0) ? _kernelEnd : 1e-6;

    if (!_scheduleAfterPublish) {
        for (MTLCommandBufferHandler h in _scheduledHandlers) h((id<MTLCommandBuffer>)self);
        [_scheduledHandlers removeAllObjects];
    }

    /* Schedule async completion retirement so commit-only callers (WindowServer, async Metal)
     * always publish IOSurfaces, present drawables, signal events, fire handlers, and reclaim pools. */
    dispatch_queue_t retireQ = (_q && _q->_completionQueue) ? _q->_completionQueue : gm_cb_retire_queue();
    dispatch_async(retireQ, ^{
        [self rdna4RetireCompleted];
    });
    return YES;
}

- (void)rdna4RetireCompleted {
    pthread_mutex_lock(&_retireMu);
    if (_completed) {
        pthread_mutex_unlock(&_retireMu);
        return;
    }
    pthread_mutex_unlock(&_retireMu);
    if (_q && RDNA4R.ok && _core.signal_val) {
        [self rdna4WaitTimelineVal:_core.signal_val];
    }
    if (_hasPm4Submit && RDNA4R.ok) {
        (void)rdna4_pm4_reclaim_ib_ring_timelines();
    }
    if (_tailRadvFence != VK_NULL_HANDLE && RDNA4R.ok) {
        VkFence tf = _tailRadvFence;
        _tailRadvFence = VK_NULL_HANDLE;
        (void)gm_cb_wait_radv_seg(NULL, (uint64_t)(uintptr_t)tf);
    }
    if (_hasPm4Submit && RDNA4R.hotpathRouter.submit_ops.wait_seq_fn) {
        void *wctx = RDNA4R.hotpathRouter.submit_ops.ctx;
        if (_pm4ComputeSeq) {
            (void)RDNA4R.hotpathRouter.submit_ops.wait_seq_fn(
                wctx, RDNA4N_HW_IP_COMPUTE, _pm4ComputeSeq, UINT64_C(5000000000));
        }
        if (_pm4WsSeq) {
            (void)RDNA4R.hotpathRouter.submit_ops.wait_seq_fn(
                wctx, _pm4WsHwIp, _pm4WsSeq, UINT64_C(5000000000));
        }
    }
    pthread_mutex_lock(&_retireMu);
    if (_completed) {
        pthread_mutex_unlock(&_retireMu);
        return;
    }
    _completed = YES;
    gm_cb_signal_available(self);

    /* Drain ONLY FIFO entries up to and including &_core under sched_mu. */
    if (_q && RDNA4R.ok) {
        (void)gm_cmd_sched_complete_up_to(&_q->_sched, &_core);
    }

    double nowSec = (double)rdna4_now() * 1e-9;
    if (_gpuStart <= 0.0) _gpuStart = (nowSec > 1e-6) ? (nowSec - 1e-6) : 1e-6;
    _gpuEnd = (nowSec > _gpuStart) ? nowSec : (_gpuStart + 1e-6);
    if (_iow.count) gm_cb_publish_iosurfaces(_iow);

    /* Apply deferred write-then-sync demotions AFTER this CB's GPU DMA copy has completed. */
    uint64_t doneSer = _pser ? _pser : atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    uint64_t nowNs = rdna4_now();
    for (RDNA4Buffer *b in _pendingSyncDemote) {
        if (b && b->_hasManaged) {
            (void)gm_managed_note_write_then_sync(&RDNA4R.managedMgr, &b->_managed, doneSer, nowNs);
        }
    }
    [_pendingSyncDemote removeAllObjects];

    for (NSArray *sig in _pendingEventSignals) {
        if (sig.count == 2) rdna4_event_set_value(sig[0], [sig[1] unsignedLongLongValue]);
    }
    [_pendingEventSignals removeAllObjects];
    [_pendingEventWaits removeAllObjects];

    NSArray *drawables = [_presentDrawables copy];
    [_presentDrawables removeAllObjects];
    NSArray *schedH = _scheduleAfterPublish ? [_scheduledHandlers copy] : nil;
    if (_scheduleAfterPublish) [_scheduledHandlers removeAllObjects];
    NSArray *compH = [_completedHandlers copy];
    [_completedHandlers removeAllObjects];
    if (_core.status != GM_CB_STATUS_ERROR) _core.status = GM_CB_STATUS_COMPLETED;
    uint64_t pser = _pser;
    pthread_mutex_unlock(&_retireMu);

    uint64_t globalDoneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    (void)gm_hotpath_reap_completed_serial(&RDNA4R.hotpathRouter, globalDoneSer);

    for (id drawable in drawables) {
        if ([drawable respondsToSelector:@selector(texture)]) {
            id tex = ((id (*)(id, SEL))objc_msgSend)(drawable, @selector(texture));
            if ([tex isKindOfClass:RDNA4Texture.class] && ((RDNA4Texture *)tex)->_ios) {
                rdna4_present_iosurface(((RDNA4Texture *)tex)->_ios, pser);
            }
        }
        if ([drawable respondsToSelector:@selector(present)]) {
            ((void (*)(id, SEL))objc_msgSend)(drawable, @selector(present));
        }
    }

    for (MTLCommandBufferHandler h in schedH) h((id<MTLCommandBuffer>)self);
    for (MTLCommandBufferHandler h in compH) h((id<MTLCommandBuffer>)self);
    [self rdna4PoolDone];
    rdna4_vram_pressure_tick(pser, rdna4_now(), NO);
    if (_retireDoneSem) dispatch_semaphore_signal(_retireDoneSem);
}

- (void)rdna4PoolDone {
    uint64_t retireSer = _pser;
    if (_pser) {
        rdna4_fence_close(_pser); _pser = 0;
    }
    gm_cb_signal_available(self);
    gm_bytes_ring_retire(&_bytesRing, retireSer);
    if (RDNA4R.ok) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        for (NSValue *v in _deferredFbs) {
            VkFramebuffer fb = (VkFramebuffer)(uintptr_t)[v pointerValue];
            if (fb != VK_NULL_HANDLE && vk->destroy_framebuffer) vk->destroy_framebuffer(RDNA4R.dev, fb, NULL);
        }
        [_deferredFbs removeAllObjects];
        for (NSValue *v in _deferredRps) {
            VkRenderPass rp = (VkRenderPass)(uintptr_t)[v pointerValue];
            if (rp != VK_NULL_HANDLE && vk->destroy_render_pass) vk->destroy_render_pass(RDNA4R.dev, rp, NULL);
        }
        [_deferredRps removeAllObjects];
        for (NSValue *v in _deferredQueryPools) {
            VkQueryPool qp = (VkQueryPool)(uintptr_t)[v pointerValue];
            if (qp != VK_NULL_HANDLE && vk->destroy_query_pool) vk->destroy_query_pool(RDNA4R.dev, qp, NULL);
        }
        [_deferredQueryPools removeAllObjects];
        if (_dp != VK_NULL_HANDLE && vk->destroy_descriptor_pool) {
            vk->destroy_descriptor_pool(RDNA4R.dev, _dp, NULL);
            _dp = VK_NULL_HANDLE;
        }
        if (_extraDps) {
            if (vk->destroy_descriptor_pool) {
                for (uint32_t i = 0u; i < _extraDpCount; ++i) {
                    if (_extraDps[i] != VK_NULL_HANDLE)
                        vk->destroy_descriptor_pool(RDNA4R.dev, _extraDps[i], NULL);
                }
            }
            free(_extraDps);
            _extraDps = NULL;
            _extraDpCount = 0u;
            _extraDpCap = 0u;
        }
    }
    if (_tailRadvFence != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_fence) {
        RDNA4R.coreDev.vk.destroy_fence(RDNA4R.dev, _tailRadvFence, NULL);
        _tailRadvFence = VK_NULL_HANDLE;
    }
    if (_eventSegments.count > 0u && _q) {
        for (RDNA4CommandSegment *seg in _eventSegments) {
            if (seg->_vk != VK_NULL_HANDLE) {
                [_q rdna4FreeCmd:seg->_vk pool:seg->_pool];
                seg->_vk = VK_NULL_HANDLE;
                seg->_pool = VK_NULL_HANDLE;
            }
        }
        [_eventSegments removeAllObjects];
        _curSegment = nil;
    }
    if (_extraSegCmds.count > 0u && _q) {
        NSUInteger n = _extraSegCmds.count;
        for (NSUInteger i = 0u; i < n; ++i) {
            VkCommandBuffer scmd = (VkCommandBuffer)(uintptr_t)[_extraSegCmds[i] pointerValue];
            VkCommandPool spool = (i < _extraSegPools.count)
                ? (VkCommandPool)(uintptr_t)[_extraSegPools[i] pointerValue] : VK_NULL_HANDLE;
            if (scmd != VK_NULL_HANDLE) [_q rdna4FreeCmd:scmd pool:spool];
        }
        [_extraSegCmds removeAllObjects];
        [_extraSegPools removeAllObjects];
    }
    if (_uploadVk != VK_NULL_HANDLE && _q) {
        [_q rdna4FreeCmd:_uploadVk pool:_uploadPool];
        _uploadVk = VK_NULL_HANDLE;
        _uploadPool = VK_NULL_HANDLE;
    }
    if (_vk != VK_NULL_HANDLE && _q) {
        [_q rdna4FreeCmd:_vk pool:_pool];
        _vk = VK_NULL_HANDLE;
        _pool = VK_NULL_HANDLE;
        _core.vk_cmd = VK_NULL_HANDLE;
    }
    _privateArenaBuf = nil;
    [_retained removeAllObjects];
}

- (void)rdna4NoteSyncDemote:(RDNA4Buffer *)buf {
    if (buf && buf->_hasManaged) [_pendingSyncDemote addObject:buf];
}

- (void)commit {
    [self rdna4Finish:NULL];
}

- (void)commitAndHold { [self commit]; }

- (void)commitAndWaitUntilSubmitted {
    [self rdna4Finish:NULL];
}

- (void)waitUntilScheduled {
    if (!_committed) [self commit];
    if (_scheduleAfterPublish) [self waitUntilCompleted];
}

- (void)waitUntilCompleted {
    if (!_committed) [self commit];
    if (_asyncCommitted && _retireDoneSem) {
        dispatch_semaphore_wait(_retireDoneSem, DISPATCH_TIME_FOREVER);
        dispatch_semaphore_signal(_retireDoneSem);
        return;
    }
    [self rdna4RetireCompleted];
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    return (id<MTLRenderCommandEncoder>)[[RDNA4RenderEncoder alloc] initWithCB:self descriptor:d];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return (id<MTLComputeCommandEncoder>)[[RDNA4ComputeEncoder alloc] initWithCB:self];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    return (id<MTLComputeCommandEncoder>)[[RDNA4ComputeEncoder alloc] initWithCommandBuffer:self dispatchType:dispatchType];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)desc {
    return (id<MTLComputeCommandEncoder>)[[RDNA4ComputeEncoder alloc] initWithCommandBuffer:self descriptor:desc];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    return (id<MTLBlitCommandEncoder>)[[RDNA4BlitEncoder alloc] initWithCB:self];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)desc {
    return (id<MTLBlitCommandEncoder>)[[RDNA4BlitEncoder alloc] initWithCommandBuffer:self descriptor:desc];
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    (void)[self rdna4EnsureRecording];
    return (id<MTLAccelerationStructureCommandEncoder>)[[GarnetAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self descriptor:nil];
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)desc {
    (void)[self rdna4EnsureRecording];
    return (id<MTLAccelerationStructureCommandEncoder>)[[GarnetAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self descriptor:desc];
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {
    (void)[self rdna4EnsureRecording];
    return (id<MTLResourceStateCommandEncoder>)rdna4_cb_new_resource_state_encoder(self, nil);
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)desc {
    (void)[self rdna4EnsureRecording];
    return (id<MTLResourceStateCommandEncoder>)rdna4_cb_new_resource_state_encoder(self, desc);
}

- (instancetype)initWithMetal4Device:(id)dev command:(VkCommandBuffer)cmd {
    id superQueue = [[RDNA4MTL4SuperQueue alloc] initWithMetal4Device:dev];
    if (!superQueue) return nil;
    self = [super initWithQueue:superQueue retainedReferences:YES];
    if (!self) return nil;
    _dev = dev;
    _vk = cmd;
    _retainedRefs = YES;
    _recording = (cmd != VK_NULL_HANDLE);
    _retained = [NSMutableArray array];
    _iow = [NSMutableArray array];
    _scheduledHandlers = [NSMutableArray array];
    _completedHandlers = [NSMutableArray array];
    _presentDrawables = [NSMutableArray array];
    _pendingEventSignals = [NSMutableArray array];
    _pendingEventWaits = [NSMutableArray array];
    _pendingSyncDemote = [NSMutableArray array];
    _deferredFbs = [NSMutableArray array];
    _deferredRps = [NSMutableArray array];
    _deferredQueryPools = [NSMutableArray array];
    _residencySnaps = [NSMutableArray array];
    gm_bytes_ring_init(&_bytesRing, RDNA4R.bytesPool.initialized ? &RDNA4R.bytesPool : NULL);
    pthread_mutex_init(&_retireMu, NULL);
    return self;
}

- (VkCommandBuffer)rdna4TrackedVK { return _vk; }
- (NSError *)rdna4Error { return _encErr; }
- (void)rdna4RetainEncoded:(id)obj { if (obj) [_retained addObject:obj]; }
- (void)rdna4RetainArgument:(id)obj { if (obj) [_retained addObject:obj]; }
- (void)rdna4UseHeap:(id)heap { if (heap) { [_retained addObject:heap]; [self rdna4MarkGlobalManagedDrain]; } }
- (void)rdna4UpdateFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class]) {
        atomic_store_explicit(&((RDNA4Fence *)fence)->_serial, _core.cb_id ?: 1ull, memory_order_release);
    }
    if (_vk != VK_NULL_HANDLE) rdna4_full_barrier(_vk);
}
- (void)rdna4WaitForFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class]) (void)rdna4_mtl_fence_take((RDNA4Fence *)fence);
    if (_vk != VK_NULL_HANDLE) rdna4_full_barrier(_vk);
}
- (BOOL)rdna4HasArgumentWrites { return _argumentTable != nil; }
- (void)rdna4ArgumentCheckpoint {}
- (void)rdna4ArgumentWriteRanges:(id)buf ranges:(NSArray<NSValue *> *)ranges candidates:(NSSet *)cands {
    (void)ranges; (void)cands;
    if (buf) [self rdna4RetainEncoded:buf];
}
static VkDescriptorPool gm_cb_create_desc_pool(void) {
    VkDescriptorPoolSize sizes[] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 128u },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 512u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128u },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 128u },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 32u },
    };
    VkDescriptorPoolCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 256u,
        .poolSizeCount = (uint32_t)(sizeof(sizes) / sizeof(sizes[0])),
        .pPoolSizes = sizes,
    };
    VkDescriptorPool p = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(RDNA4R.dev, &ci, NULL, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    return p;
}

- (VkDescriptorSet)rdna4AllocSet:(VkDescriptorSetLayout)l {
    if (!RDNA4R.ok || l == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    if (_dp == VK_NULL_HANDLE) {
        _dp = gm_cb_create_desc_pool();
        if (_dp == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    }
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = _dp,
        .descriptorSetCount = 1u,
        .pSetLayouts = &l,
    };
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VkResult r = vkAllocateDescriptorSets(RDNA4R.dev, &ai, &ds);
    if (r == VK_SUCCESS) return ds;
    if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) return VK_NULL_HANDLE;

    /* Chain a fresh descriptor pool on exhaustion so CBs >256 sets never drop bindings. */
    VkDescriptorPool nextDp = gm_cb_create_desc_pool();
    if (nextDp == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    if (_extraDpCount == _extraDpCap) {
        uint32_t nc = _extraDpCap ? (_extraDpCap * 2u) : 4u;
        VkDescriptorPool *np = (VkDescriptorPool *)realloc(_extraDps, nc * sizeof(*np));
        if (!np) {
            vkDestroyDescriptorPool(RDNA4R.dev, nextDp, NULL);
            return VK_NULL_HANDLE;
        }
        _extraDps = np;
        _extraDpCap = nc;
    }
    _extraDps[_extraDpCount++] = _dp;
    _dp = nextDp;
    ai.descriptorPool = _dp;
    if (vkAllocateDescriptorSets(RDNA4R.dev, &ai, &ds) != VK_SUCCESS) return VK_NULL_HANDLE;
    return ds;
}
- (void)rdna4CBRead:(id)res { if (res) [self rdna4RetainEncoded:res]; }
- (BOOL)rdna4IOFirstTouch:(RDNA4Texture *)tex { (void)tex; return NO; }
- (void)rdna4DispNote:(RDNA4Texture *)tex bits:(uint32_t)bits pso:(id)pso { (void)tex; (void)bits; (void)pso; }
- (BOOL)rdna4EncodeOrderedHostAction:(BOOL (^)(NSError **))action error:(NSError **)error {
    if (!action) return YES;
    return action(error);
}
- (BOOL)rdna4NeedsMetal4LinearInit { return NO; }
- (BOOL)rdna4FinishMetal4RecordingWithLinearInit:(VkCommandBuffer)linearInit {
    (void)linearInit;
    if (_encErr) return NO;
    for (RDNA4Texture *t in _iow) {
        if (!rdna4_ios_writeback_ex(_vk, t, [t rdna4IsIOS])) {
            [self rdna4Fail:rdna4_err(51, @"read-only NoCopy IOSurface writeback refused")];
            return NO;
        }
    }
    return _encErr == nil;
}
- (void)rdna4AttachSharedLogState:(id)logState ringBuffer:(id)ringBuf dictionaries:(NSArray *)dicts {
    if (logState) [_retained addObject:logState];
    if (ringBuf) [_retained addObject:ringBuf];
    if (dicts) [_retained addObject:dicts];
}
- (void)rdna4AttachResidencySnapshot:(RDNA4ResidencySnapshot *)snap {
    if (snap) [_residencySnaps addObject:snap];
}
- (void)rdna4CollectMetal4SurfaceIDs:(NSMutableSet *)outIds {
    if (!outIds) return;
    for (RDNA4Texture *t in _iow) {
        if (t->_iosId) [outIds addObject:@(t->_iosId)];
    }
}
- (void)rdna4PublishMetal4Submission:(uint64_t)epoch { (void)epoch; }
- (NSArray *)rdna4Metal4FenceUpdates { return @[]; }
- (NSArray *)rdna4Metal4FenceWaits { return @[]; }
- (void)rdna4FailMetal4FenceUpdates:(VkResult)fault { (void)fault; }
- (void)rdna4RetireMetal4Recording {
    if (_iow.count && !_encErr) gm_cb_publish_iosurfaces(_iow);
    [self rdna4PoolDone];
}
- (BOOL)rdna4HasResidency { return _residencySnaps.count > 0; }
- (BOOL)rdna4HasIOTouches { return _iow.count > 0; }
- (BOOL)rdna4CurrentSegmentIsCompute { return _core.uses_compute_queue ? YES : NO; }
- (void)rdna4FlushManagedBuffer:(RDNA4Buffer *)buf endPass:(void (^)(void))endPass {
    if (buf && buf->_hasManaged && [buf rdna4ManagedHasDirty]) {
        if (endPass) endPass();
        [self rdna4TouchManaged:buf];
    }
}
- (void)rdna4FlushPendingBarrierForTransferPreserveNative:(BOOL)preserveNative { (void)preserveNative; }
- (void)rdna4NotePendingBarrier:(uint32_t)dirtyMask { (void)dirtyMask; }
- (BOOL)rdna4FillSet:(VkDescriptorSet)set bindings:(const RDNA4PB *)pb count:(uint32_t)n state:(const RDNA4StageState *)st stage:(const char *)nm {
    (void)nm;
    if (!RDNA4R.ok || set == VK_NULL_HANDLE || !pb || !n || !st) return YES;
    VkWriteDescriptorSet writes[64];
    VkDescriptorBufferInfo binfo[64];
    VkDescriptorImageInfo iinfo[64];
    uint32_t nw = 0u;
    for (uint32_t i = 0u; i < n && nw < 64u; ++i) {
        const RDNA4PB *b = &pb[i];
        if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            uint32_t slot = b->binding < 31u ? b->binding : 0u;
            RDNA4Buffer *rb = st->buf[slot].b;
            RDNA4Buffer *useBuf = rb ?: rdna4_dummy_buffer(_dev);
            VkBuffer vkb = useBuf ? [useBuf vkBuffer] : VK_NULL_HANDLE;
            VkDeviceSize off = rb ? (VkDeviceSize)st->buf[slot].off : 0u;
            VkDeviceSize rng = rb ? VK_WHOLE_SIZE : 256u;
            binfo[nw] = (VkDescriptorBufferInfo){ .buffer = vkb, .offset = off, .range = rng };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set, .dstBinding = b->binding, .descriptorCount = 1u,
                .descriptorType = b->type, .pBufferInfo = &binfo[nw],
            };
            nw++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                   b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            uint32_t slot = (b->binding >= 32u && b->binding < 160u) ? (b->binding - 32u) : (b->binding < 128u ? b->binding : 0u);
            RDNA4Texture *rt = st->tex[slot] ?: rdna4_dummy_texture(_dev);
            VkImageView iv = rt ? [rt vkView] : VK_NULL_HANDLE;
            VkImageLayout lay = (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            iinfo[nw] = (VkDescriptorImageInfo){ .imageView = iv, .imageLayout = lay };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set, .dstBinding = b->binding, .descriptorCount = 1u,
                .descriptorType = b->type, .pImageInfo = &iinfo[nw],
            };
            nw++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_SAMPLER) {
            uint32_t slot = (b->binding >= 160u && b->binding < 176u) ? (b->binding - 160u) : (b->binding < 16u ? b->binding : 0u);
            RDNA4SamplerState *rs = st->smp[slot] ?: rdna4_dummy_sampler(_dev);
            iinfo[nw] = (VkDescriptorImageInfo){ .sampler = rs ? [rs vkSampler] : VK_NULL_HANDLE };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set, .dstBinding = b->binding, .descriptorCount = 1u,
                .descriptorType = b->type, .pImageInfo = &iinfo[nw],
            };
            nw++;
        }
    }
    if (nw > 0u) vkUpdateDescriptorSets(RDNA4R.dev, nw, writes, 0u, NULL);
    return YES;
}

@end
