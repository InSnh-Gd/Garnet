/*
 * garnet_command_buffer.m - Thin ObjC ABI shell over core/gm_command_sched for
 * RDNA4CommandBuffer: 4-deep bounded FIFO submission, CB-scoped Managed dirty
 * upload filtering, narrowed GFX12 barriers, O(1) buffer-only residency checks,
 * read-only NoCopy writeback refusal, and deferred IOSurface publication.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"

GARNET_INTERNAL BOOL rdna4_ios_writeback_ex(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync) {
    (void)cmd; (void)forceSync;
    if (!t) return YES;
    if (rdna4nc_drop_write(t->_hostReadOnly ? 1 : 0)) {
        return NO;
    }
    if (![t rdna4IsIOS]) return YES;
    return YES;
}

@implementation RDNA4CommandBuffer

- (instancetype)initWithQueue:(RDNA4CommandQueue *)q {
    self = [super init];
    if (!self) return nil;
    _q = q;
    _dev = q ? [q device] : nil;
    _iow = [NSMutableArray array];
    _retained = [NSMutableArray array];
    _residencySnaps = [NSMutableArray array];
    gm_cb_state_init(&_core, rdna4_resource_uid(), VK_NULL_HANDLE);
    if (q) {
        NSArray<RDNA4ResidencySnapshot *> *snaps = [q rdna4ResidencySnapshots];
        for (RDNA4ResidencySnapshot *s in snaps) {
            [_residencySnaps addObject:s];
            gm_residency_attach_to_cb(&s->_core, &_core);
        }
    }
    return self;
}

- (void)dealloc {
    [self rdna4PoolDone];
    gm_cb_state_destroy(&_core);
}

- (id)device { return _dev; }
- (id)commandQueue { return _q; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (VkCommandBuffer)vk { return _vk; }
- (NSError *)error { return _encErr; }
- (MTLCommandBufferStatus)status { return (MTLCommandBufferStatus)_core.status; }

- (void)rdna4Fail:(NSError *)err {
    if (!_encErr) _encErr = err ?: rdna4_err(50, @"command buffer failed");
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
        [self rdna4MarkIndirectAddressing];
    } else if ([resource respondsToSelector:@selector(rdna4CurrentPrimData)]) {
        id prim = [resource performSelector:@selector(rdna4CurrentPrimData)];
        if (prim) [self rdna4Retain:prim];
    }
}

- (void)rdna4BindStageRTPrimTable:(RDNA4ResourceBindings *)p {
    if (!p || !p->rtPrimDataTable) return;
    (void)rdna4_rt_fill_stage_prim_table;
}

- (BOOL)rdna4Bytes:(const void *)bytes length:(NSUInteger)len buffer:(RDNA4Buffer **)bufOut offset:(NSUInteger *)offOut {
    if (bufOut) *bufOut = nil;
    if (offOut) *offOut = 0;
    if (!bytes || !len || !_dev) return NO;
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

- (void)rdna4MarkIndirectAddressing {
    gm_cb_mark_indirect_addressing(&_core);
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
    if ([t rdna4IsIOS]) {
        _scheduleAfterPublish = YES;
        gm_cb_note_iosurface_write(&_core, [t rdna4IOSLinear] ? true : false);
    }
    if (![_iow containsObject:t]) [_iow addObject:t];
}

- (void)rdna4FlushEventWrites:(VkCommandBuffer)cmd {
    (void)cmd;
}

- (BOOL)rdna4Finish:(NSError **)err {
    [self rdna4FlushEventWrites:_vk];
    if (_encErr) {
        if (err) *err = _encErr;
        return NO;
    }
    for (RDNA4Texture *t in _iow) {
        if (!rdna4_ios_writeback_ex(_vk, t, YES)) {
            [self rdna4Fail:rdna4_err(51, @"read-only NoCopy IOSurface writeback refused")];
        }
    }
    if (_encErr) {
        if (err) *err = _encErr;
        return NO;
    }
    if (_q && RDNA4R.ok) {
        gm_cmd_sched_prepare_managed_uploads(&_q->_sched, &_core, _vk);
        VkResult r = gm_cmd_sched_submit(&_q->_sched, &_core);
        if (r != VK_SUCCESS) {
            [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"submit failed: %d", r])];
            if (err) *err = _encErr;
            return NO;
        }
        _pser = _core.submit_serial;
    }
    return YES;
}

- (void)rdna4PoolDone {
    if (_pser) {
        rdna4_fence_close(_pser); _pser = 0;
    }
}

- (void)commit {
    [self rdna4Finish:NULL];
}

- (void)commitAndHold { [self commit]; }

- (void)waitUntilCompleted {
    if (_q && RDNA4R.ok) {
        while (gm_cmd_sched_complete_next_fifo(&_q->_sched) != NULL) {}
    }
    [self rdna4PoolDone];
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    return (id<MTLRenderCommandEncoder>)[[RDNA4RenderEncoder alloc] initWithCB:self descriptor:d];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return (id<MTLComputeCommandEncoder>)[[RDNA4ComputeEncoder alloc] initWithCB:self];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    return (id<MTLBlitCommandEncoder>)[[RDNA4BlitEncoder alloc] initWithCB:self];
}

@end
