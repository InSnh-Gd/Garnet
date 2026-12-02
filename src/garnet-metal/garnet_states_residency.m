/*
 * garnet_states_residency.m - Production ObjC ABI shell over core/gm_states_residency
 * for RDNA4SamplerState, RDNA4DepthStencilState, RDNA4Fence, RDNA4FenceCheckpoint,
 * RDNA4ResidencySnapshot, and RDNA4ResidencySet (preserving O(1) buffer-only residency
 * fast path with zero per-dispatch heap allocation or buffer scan).
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"

static NSMapTable<NSNumber *, RDNA4SamplerState *> *g_v4Samplers = nil;
static pthread_mutex_t g_smpRegMu = PTHREAD_MUTEX_INITIALIZER;

GARNET_INTERNAL void rdna4_destroy_sampler(VkSampler smp) {
    if (smp != VK_NULL_HANDLE) gm_sampler_release(&RDNA4R.samplerMgr, smp);
}

GARNET_INTERNAL RDNA4SamplerState *rdna4_v4_lookup_sampler(uint64_t resId) {
    if (!resId) return nil;
    pthread_mutex_lock(&g_smpRegMu);
    RDNA4SamplerState *s = [g_v4Samplers objectForKey:@(resId)];
    pthread_mutex_unlock(&g_smpRegMu);
    return s;
}

GARNET_INTERNAL uint64_t rdna4_v4_register_sampler_state(RDNA4SamplerState *smp) {
    if (!smp) return 0ull;
    if (smp->_v4ResId) return smp->_v4ResId;
    uint32_t slot = gm_bindless_heap_alloc(&RDNA4R.bindlessHeap,
                                           atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire));
    if (slot == UINT32_MAX) return 0ull;
    smp->_v4ResId = (uint64_t)(slot + 1u);
    pthread_mutex_lock(&g_smpRegMu);
    if (!g_v4Samplers) g_v4Samplers = [NSMapTable strongToWeakObjectsMapTable];
    [g_v4Samplers setObject:smp forKey:@(smp->_v4ResId)];
    pthread_mutex_unlock(&g_smpRegMu);
    return smp->_v4ResId;
}

GARNET_INTERNAL uint64_t rdna4_v4_sampler_storage_resource_id(RDNA4SamplerStorage *st) {
    if (!st) return 0ull;
    uint32_t slot = gm_bindless_heap_alloc(&RDNA4R.bindlessHeap,
                                           atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire));
    return (slot == UINT32_MAX) ? 0ull : (uint64_t)(slot + 1u);
}

GARNET_INTERNAL void rdna4_v4_release_constexpr_sampler(uint64_t resId) {
    if (!resId) return;
    uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
    gm_bindless_heap_retire(&RDNA4R.bindlessHeap, (uint32_t)(resId - 1u), ser);
}

@implementation RDNA4SamplerState

+ (void)load {
    Protocol *protos[] = { @protocol(MTLSamplerState) };
    rdna4_add_protocols(self, protos, 1u);
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLSamplerDescriptor *)d {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [d.label copy];
    _key = (gm_sampler_key_t){
        .min_filter = (uint8_t)d.minFilter,
        .mag_filter = (uint8_t)d.magFilter,
        .mip_filter = (uint8_t)d.mipFilter,
        .s_addr = (uint8_t)d.sAddressMode,
        .t_addr = (uint8_t)d.tAddressMode,
        .r_addr = (uint8_t)d.rAddressMode,
        .border_color = (uint8_t)d.borderColor,
        .normalized_coords = d.normalizedCoordinates ? 1u : 0u,
        .compare_func = (uint8_t)d.compareFunction,
        .max_anisotropy = (uint8_t)(d.maxAnisotropy ? d.maxAnisotropy : 1u),
        .lod_min_clamp = d.lodMinClamp,
        .lod_max_clamp = d.lodMaxClamp,
    };
    if (RDNA4R.ok) {
        if (gm_sampler_acquire(&RDNA4R.samplerMgr, &_key, &_smp) != VK_SUCCESS) return nil;
    }
    return self;
}

- (void)dealloc {
    if (_v4ResId) rdna4_v4_release_constexpr_sampler(_v4ResId);
    if (_smp != VK_NULL_HANDLE) gm_sampler_release(&RDNA4R.samplerMgr, _smp);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (VkSampler)vkSampler { return _smp; }
- (uint64_t)rdna4ResourceId { return _storage ? rdna4_v4_sampler_storage_resource_id(_storage) : rdna4_v4_register_sampler_state(self); }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = [self rdna4ResourceId] }; }

@end

@implementation RDNA4DepthStencilState

+ (void)load {
    Protocol *protos[] = { @protocol(MTLDepthStencilState) };
    rdna4_add_protocols(self, protos, 1u);
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLDepthStencilDescriptor *)d {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [d.label copy];
    gm_stencil_desc_t front, back;
    gm_stencil_desc_t *fp = NULL, *bp = NULL;
    if (d.frontFaceStencil) {
        front = (gm_stencil_desc_t){
            .compare_fn = (uint32_t)d.frontFaceStencil.stencilCompareFunction,
            .stencil_fail_op = (uint32_t)d.frontFaceStencil.stencilFailureOperation,
            .depth_fail_op = (uint32_t)d.frontFaceStencil.depthFailureOperation,
            .depth_stencil_pass_op = (uint32_t)d.frontFaceStencil.depthStencilPassOperation,
            .read_mask = d.frontFaceStencil.readMask,
            .write_mask = d.frontFaceStencil.writeMask,
        };
        fp = &front;
    }
    if (d.backFaceStencil) {
        back = (gm_stencil_desc_t){
            .compare_fn = (uint32_t)d.backFaceStencil.stencilCompareFunction,
            .stencil_fail_op = (uint32_t)d.backFaceStencil.stencilFailureOperation,
            .depth_fail_op = (uint32_t)d.backFaceStencil.depthFailureOperation,
            .depth_stencil_pass_op = (uint32_t)d.backFaceStencil.depthStencilPassOperation,
            .read_mask = d.backFaceStencil.readMask,
            .write_mask = d.backFaceStencil.writeMask,
        };
        bp = &back;
    }
    gm_depth_stencil_build((uint32_t)d.depthCompareFunction,
                           d.isDepthWriteEnabled ? true : false, fp, bp, &_state);
    return self;
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (const gm_depth_stencil_state_t *)rdna4State { return &_state; }

@end

@implementation RDNA4Fence

+ (void)load {
    Protocol *protos[] = { @protocol(MTLFence) };
    rdna4_add_protocols(self, protos, 1u);
}

- (instancetype)initWithDevice:(id)dev {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    atomic_init(&_serial, 0ull);
    return self;
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }

@end

@implementation RDNA4FenceCheckpoint
@end

GARNET_INTERNAL uint64_t rdna4_fence_take(RDNA4Fence *f) {
    return f ? atomic_load_explicit(&f->_serial, memory_order_acquire) : 0ull;
}

GARNET_INTERNAL void rdna4_fence_give(RDNA4Fence *f, uint64_t serial) {
    if (f) atomic_store_explicit(&f->_serial, serial, memory_order_release);
}

GARNET_INTERNAL BOOL rdna4_fence_wait_serial(uint64_t serial, uint64_t timeoutNs) {
    uint64_t deadline = rdna4_now() + timeoutNs;
    while (atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire) < serial) {
        if (gm_vk_is_quarantined(&RDNA4R.coreDev)) return NO;
        if (rdna4_now() >= deadline) return NO;
        usleep(100);
    }
    return YES;
}

GARNET_INTERNAL BOOL rdna4_event_is_shared(id ev) { (void)ev; return NO; }
GARNET_INTERNAL uint64_t rdna4_event_value(id ev) { (void)ev; return 0ull; }
GARNET_INTERNAL void rdna4_event_set_value(id ev, uint64_t val) { (void)ev; (void)val; }
GARNET_INTERNAL BOOL rdna4_event_failed(id ev) { (void)ev; return NO; }
GARNET_INTERNAL void rdna4_event_fail_signals(id ev, NSError *err) { (void)ev; (void)err; }

@implementation RDNA4ResidencySnapshot

- (void)dealloc {
    gm_residency_snapshot_destroy(&_core);
}

- (BOOL)rdna4NeedsPerDispatchScan {
    return gm_residency_snapshot_needs_per_dispatch_scan(&_core) ? YES : NO;
}

- (uint64_t)rdna4Generation {
    return _core.generation;
}

@end

@implementation RDNA4ResidencySet

+ (void)load {
    if (@available(macOS 15.0, *)) {
        Protocol *protos[] = { @protocol(MTLResidencySet) };
        rdna4_add_protocols(self, protos, 1u);
    }
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLResidencySetDescriptor *)desc error:(NSError **)err {
    (void)err;
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [desc.label copy];
    pthread_mutex_init(&_mu, NULL);
    rdna4rs_init(&_set, (uint32_t)(desc.initialCapacity ?: 16));
    _stagedObjs = [NSMutableDictionary dictionary];
    _committedObjs = [NSMutableDictionary dictionary];
    _snapshot = [RDNA4ResidencySnapshot new];
    gm_residency_snapshot_init(&_snapshot->_core, 0ull);
    return self;
}

- (void)dealloc {
    rdna4rs_destroy(&_set);
    pthread_mutex_destroy(&_mu);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }

static uint64_t gm_alloc_key(id obj) {
    return (uint64_t)(uintptr_t)(__bridge void *)obj;
}

static gm_res_alloc_kind_t gm_classify_alloc(id obj) {
    if ([obj isKindOfClass:RDNA4Buffer.class]) return GM_RES_ALLOC_BUFFER;
    if ([obj isKindOfClass:RDNA4Heap.class]) return GM_RES_ALLOC_HEAP;
    if ([obj isKindOfClass:RDNA4Texture.class]) return GM_RES_ALLOC_TEXTURE_NON_ASYNC;
    return GM_RES_ALLOC_OTHER;
}

- (void)addAllocation:(id<MTLAllocation>)alloc {
    if (!alloc) return;
    uint64_t k = gm_alloc_key(alloc);
    uint64_t sz = [alloc respondsToSelector:@selector(allocatedSize)] ? [alloc allocatedSize] : 0ull;
    pthread_mutex_lock(&_mu);
    rdna4rs_stage_add(&_set, k, sz);
    _stagedObjs[@(k)] = alloc;
    pthread_mutex_unlock(&_mu);
}

- (void)addAllocations:(const id<MTLAllocation> *)allocs count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self addAllocation:allocs[i]];
}

- (void)removeAllocation:(id<MTLAllocation>)alloc {
    if (!alloc) return;
    uint64_t k = gm_alloc_key(alloc);
    pthread_mutex_lock(&_mu);
    rdna4rs_stage_remove(&_set, k);
    [_stagedObjs removeObjectForKey:@(k)];
    pthread_mutex_unlock(&_mu);
}

- (void)removeAllocations:(const id<MTLAllocation> *)allocs count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self removeAllocation:allocs[i]];
}

- (void)removeAllAllocations {
    pthread_mutex_lock(&_mu);
    rdna4rs_stage_remove_all(&_set);
    [_stagedObjs removeAllObjects];
    pthread_mutex_unlock(&_mu);
}

- (void)commit {
    pthread_mutex_lock(&_mu);
    rdna4rs_commit(&_set);
    [_committedObjs removeAllObjects];
    [_committedObjs addEntriesFromDictionary:_stagedObjs];

    RDNA4ResidencySnapshot *snap = [RDNA4ResidencySnapshot new];
    gm_residency_snapshot_init(&snap->_core, _set.generation);

    NSMutableArray *nonAsyncTex = nil;
    NSMutableArray *heaps = nil;
    for (NSNumber *k in _committedObjs) {
        id obj = _committedObjs[k];
        gm_res_alloc_kind_t kind = gm_classify_alloc(obj);
        uint64_t sz = [obj respondsToSelector:@selector(allocatedSize)] ? [obj allocatedSize] : 0ull;
        gm_residency_snapshot_add(&snap->_core, k.unsignedLongLongValue, sz, kind);
        if (kind == GM_RES_ALLOC_TEXTURE_NON_ASYNC) {
            if (!nonAsyncTex) nonAsyncTex = [NSMutableArray array];
            [nonAsyncTex addObject:obj];
        } else if (kind == GM_RES_ALLOC_HEAP) {
            if (!heaps) heaps = [NSMutableArray array];
            [heaps addObject:obj];
        }
    }
    snap->_retainedAllocs = _committedObjs.allValues;
    snap->_nonAsyncTextures = nonAsyncTex;
    snap->_heaps = heaps;
    _snapshot = snap;
    pthread_mutex_unlock(&_mu);
}

- (void)requestResidency {}
- (void)endResidency {}

- (NSUInteger)allocationCount {
    pthread_mutex_lock(&_mu);
    NSUInteger c = _committedObjs.count;
    pthread_mutex_unlock(&_mu);
    return c;
}

- (uint64_t)allocatedSize {
    pthread_mutex_lock(&_mu);
    uint64_t sz = _set.committed_bytes;
    pthread_mutex_unlock(&_mu);
    return sz;
}

- (NSArray<id<MTLAllocation>> *)allAllocations {
    pthread_mutex_lock(&_mu);
    NSArray *arr = _committedObjs.allValues ?: @[];
    pthread_mutex_unlock(&_mu);
    return arr;
}

- (BOOL)containsAllocation:(id<MTLAllocation>)alloc {
    if (!alloc) return NO;
    uint64_t k = gm_alloc_key(alloc);
    pthread_mutex_lock(&_mu);
    BOOL has = (_committedObjs[@(k)] != nil);
    pthread_mutex_unlock(&_mu);
    return has;
}

- (RDNA4ResidencySnapshot *)rdna4Snapshot {
    pthread_mutex_lock(&_mu);
    RDNA4ResidencySnapshot *s = _snapshot;
    pthread_mutex_unlock(&_mu);
    return s;
}

@end
