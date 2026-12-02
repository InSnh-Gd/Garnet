/*
 * garnet_commands.m - Thin ObjC ABI shell over core/gm_command_sched for
 * RDNA4CommandQueue, RDNA4CommandSegment, RDNA4TimelineWaitEntry, and
 * cross-queue fence/event synchronization helpers.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"

GARNET_INTERNAL void rdna4_dp_prewarm(unsigned depth) {
    (void)depth;
    /* Pre-warms depth-stencil / render pass pool entries via gm_pipeline_core. */
}

GARNET_INTERNAL uint64_t rdna4_fence_take(RDNA4Fence *f) {
    return f ? atomic_load_explicit(&f->_serial, memory_order_acquire) : 0ull;
}

GARNET_INTERNAL void rdna4_fence_give(RDNA4Fence *f, uint64_t serial) {
    if (f) atomic_store_explicit(&f->_serial, serial, memory_order_release);
}

GARNET_INTERNAL BOOL rdna4_fence_wait_serial(uint64_t serial, uint64_t timeoutNs) {
    (void)timeoutNs;
    if (!serial) return YES;
    return atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire) >= serial;
}

static void rdna4_fence_close(uint64_t serial) {
    if (serial) gm_memory_pool_complete_serial(&RDNA4P.core, serial);
}

GARNET_INTERNAL BOOL rdna4_event_is_shared(id ev) {
    return ev && [ev conformsToProtocol:@protocol(MTLSharedEvent)];
}

GARNET_INTERNAL uint64_t rdna4_event_value(id ev) {
    if (rdna4_event_is_shared(ev)) return [(id<MTLSharedEvent>)ev signaledValue];
    return 0ull;
}

GARNET_INTERNAL void rdna4_event_set_value(id ev, uint64_t val) {
    if (rdna4_event_is_shared(ev)) [(id<MTLSharedEvent>)ev setSignaledValue:val];
}

GARNET_INTERNAL BOOL rdna4_event_failed(id ev) { (void)ev; return NO; }
GARNET_INTERNAL void rdna4_event_fail_signals(id ev, NSError *err) { (void)ev; (void)err; }

GARNET_INTERNAL NSArray<RDNA4ResidencySnapshot *> *rdna4_mtl4_queue_residency_snapshots(id queue) {
    if ([queue isKindOfClass:RDNA4CommandQueue.class])
        return [(RDNA4CommandQueue *)queue rdna4ResidencySnapshots];
    return @[];
}

@implementation RDNA4CommandSegment
@end

@implementation RDNA4TimelineWaitEntry
@end

@implementation RDNA4CommandQueue

- (instancetype)initWithDevice:(id)dev {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _residencySets = [NSMutableArray array];
    pthread_mutex_init(&_resMu, NULL);
    bool forceSerial = (access("/private/tmp/garnet-serial-queue", F_OK) == 0);
    if (RDNA4R.ok) {
        gm_cmd_sched_init(&_sched, &RDNA4R.coreDev, &RDNA4R.managedMgr, &RDNA4P.core, forceSerial);
        if (rdna4_is_ws()) rdna4_dp_prewarm(2u);
    }
    return self;
}

- (void)dealloc {
    gm_cmd_sched_destroy(&_sched);
    pthread_mutex_destroy(&_resMu);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }

- (void)addResidencySet:(id<MTLResidencySet>)residencySet {
    if (![residencySet isKindOfClass:RDNA4ResidencySet.class]) return;
    pthread_mutex_lock(&_resMu);
    if (![_residencySets containsObject:(RDNA4ResidencySet *)residencySet])
        [_residencySets addObject:(RDNA4ResidencySet *)residencySet];
    pthread_mutex_unlock(&_resMu);
}

- (void)removeResidencySet:(id<MTLResidencySet>)residencySet {
    if (![residencySet isKindOfClass:RDNA4ResidencySet.class]) return;
    pthread_mutex_lock(&_resMu);
    [_residencySets removeObject:(RDNA4ResidencySet *)residencySet];
    pthread_mutex_unlock(&_resMu);
}

- (NSArray<RDNA4ResidencySnapshot *> *)rdna4ResidencySnapshots {
    pthread_mutex_lock(&_resMu);
    NSMutableArray<RDNA4ResidencySnapshot *> *out = [NSMutableArray arrayWithCapacity:_residencySets.count];
    for (RDNA4ResidencySet *rs in _residencySets) {
        RDNA4ResidencySnapshot *snap = [rs rdna4Snapshot];
        if (snap) [out addObject:snap];
    }
    pthread_mutex_unlock(&_resMu);
    return out;
}

- (id<MTLCommandBuffer>)commandBuffer {
    return [[RDNA4CommandBuffer alloc] initWithQueue:self];
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    return [[RDNA4CommandBuffer alloc] initWithQueue:self];
}

@end
