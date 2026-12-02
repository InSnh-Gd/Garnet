/*
 * garnet_states_residency.m - Thin ObjC ABI shell for RDNA4SamplerState,
 * RDNA4DepthStencilState, RDNA4Fence, RDNA4ResidencySet, and RDNA4ResidencySnapshot.
 *
 * Implements O(1) generation-stamped residency snapshot summary flags + dedicated
 * non-async texture / heap side arrays so per-dispatch residency checks execute in
 * O(1) with ZERO heap allocations and ZERO buffer scans when only buffers are resident.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"

static pthread_mutex_t g_smpRegMu = PTHREAD_MUTEX_INITIALIZER;
static NSMapTable<NSNumber *, RDNA4SamplerState *> *g_v4Samplers = nil;

GARNET_INTERNAL void rdna4_destroy_sampler(VkSampler smp) {
    gm_sampler_release(&RDNA4R.samplerMgr, smp);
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
    (void)st;
    return 0ull;
}

GARNET_INTERNAL void rdna4_v4_release_constexpr_sampler(uint64_t resId) {
    if (!resId) return;
    uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
    gm_bindless_heap_retire(&RDNA4R.bindlessHeap, (uint32_t)(resId - 1u), ser);
}

@implementation RDNA4SamplerState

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
    gm_depth_stencil_build((uint32_t)d.depthCompareFunction, d.isDepthWriteEnabled ? true : false,
                           fp, bp, &_state);
    return self;
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (const gm_depth_stencil_state_t *)rdna4State { return &_state; }

@end

@implementation RDNA4Fence
- (instancetype)initWithDevice:(id)dev {
    if ((self = [super init])) { _dev = dev; atomic_init(&_serial, 0ull); }
    return self;
}
- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
@end

@implementation RDNA4FenceCheckpoint
@end

@implementation RDNA4ResidencySnapshot

- (instancetype)init {
    if ((self = [super init])) gm_residency_init(&_core);
    return self;
}

- (void)dealloc {
    gm_residency_destroy(&_core);
}

- (BOOL)rdna4NeedsPerDispatchScan {
    return gm_residency_needs_per_dispatch_scan(&_core) ? YES : NO;
}

- (uint64_t)rdna4Generation {
    return _core.generation;
}

@end

static gm_res_alloc_kind_t gm_classify_residency_alloc(id obj) {
    if ([obj isKindOfClass:RDNA4Buffer.class]) return GM_RES_KIND_BUFFER;
    if ([obj isKindOfClass:RDNA4Heap.class]) return GM_RES_KIND_HEAP;
    if ([obj isKindOfClass:RDNA4Texture.class]) {
        RDNA4Texture *t = (RDNA4Texture *)obj;
        return t->_ios ? GM_RES_KIND_TEXTURE_NON_ASYNC : GM_RES_KIND_TEXTURE_ASYNC;
    }
    return GM_RES_KIND_BUFFER;
}

@implementation RDNA4ResidencySet

- (instancetype)initWithDevice:(id)dev descriptor:(MTLResidencySetDescriptor *)desc error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    if (!rdna4rs_init(&_set, desc ? (uint64_t)desc.initialCapacity : 0ull)) {
        if (err) *err = rdna4_err(70, @"invalid MTLResidencySet initialCapacity");
        return nil;
    }
    _dev = dev;
    _lbl = [desc.label copy];
    pthread_mutex_init(&_mu, NULL);
    _stagedObjs = [NSMutableDictionary dictionary];
    _committedObjs = [NSMutableDictionary dictionary];
    _snapshot = [RDNA4ResidencySnapshot new];
    return self;
}

- (void)dealloc {
    rdna4rs_destroy(&_set);
    pthread_mutex_destroy(&_mu);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (NSUInteger)allocationCount {
    pthread_mutex_lock(&_mu);
    NSUInteger n = (NSUInteger)rdna4rs_count(&_set);
    pthread_mutex_unlock(&_mu);
    return n;
}
- (uint64_t)allocatedSize {
    pthread_mutex_lock(&_mu);
    uint64_t sz = rdna4rs_allocated_size(&_set);
    pthread_mutex_unlock(&_mu);
    return sz;
}

- (void)addAllocation:(id<MTLAllocation>)alloc {
    if (!alloc) return;
    uintptr_t key = (uintptr_t)(__bridge void *)alloc;
    uint64_t sz = [alloc respondsToSelector:@selector(allocatedSize)] ? alloc.allocatedSize : 0ull;
    pthread_mutex_lock(&_mu);
    if (rdna4rs_add(&_set, key, sz)) _stagedObjs[@(key)] = alloc;
    pthread_mutex_unlock(&_mu);
}

- (void)removeAllocation:(id<MTLAllocation>)alloc {
    if (!alloc) return;
    uintptr_t key = (uintptr_t)(__bridge void *)alloc;
    pthread_mutex_lock(&_mu);
    int remPending = 0;
    rdna4rs_remove(&_set, key, &remPending);
    if (remPending) [_stagedObjs removeObjectForKey:@(key)];
    pthread_mutex_unlock(&_mu);
}

- (void)removeAllAllocations {
    pthread_mutex_lock(&_mu);
    rdna4rs_remove_all(&_set);
    [_stagedObjs removeAllObjects];
    pthread_mutex_unlock(&_mu);
}

/* Incremental delta commit: updates committed map via rdna4rs_diff_t and refreshes
 * generation-stamped C11 snapshot summary flags + non-async texture / heap side arrays
 * so per-dispatch residency checks are strictly O(1) for buffer-only residency sets. */
- (void)commit {
    pthread_mutex_lock(&_mu);
    rdna4rs_diff_t diff;
    if (rdna4rs_commit(&_set, &diff)) {
        for (size_t i = 0; i < diff.removed_count; ++i) {
            [_committedObjs removeObjectForKey:@(diff.removed[i])];
        }
        for (size_t i = 0; i < diff.added_count; ++i) {
            NSNumber *k = @(diff.added[i]);
            id obj = _stagedObjs[k];
            if (obj) _committedObjs[k] = obj;
        }
        [_stagedObjs removeAllObjects];

        RDNA4ResidencySnapshot *snap = [RDNA4ResidencySnapshot new];
        NSMutableArray *nonAsyncTexs = nil;
        NSMutableArray *heaps = nil;
        for (NSNumber *k in _committedObjs) {
            id obj = _committedObjs[k];
            gm_res_alloc_kind_t kind = gm_classify_residency_alloc(obj);
            gm_residency_add_typed(&snap->_core, (uintptr_t)k.unsignedLongLongValue, kind);
            if (kind == GM_RES_KIND_TEXTURE_NON_ASYNC) {
                if (!nonAsyncTexs) nonAsyncTexs = [NSMutableArray array];
                [nonAsyncTexs addObject:obj];
            } else if (kind == GM_RES_KIND_HEAP) {
                if (!heaps) heaps = [NSMutableArray array];
                [heaps addObject:obj];
            }
        }
        snap->_retainedAllocs = _committedObjs.allValues;
        snap->_nonAsyncTextures = nonAsyncTexs;
        snap->_heaps = heaps;
        snap->_core.generation = rdna4rs_generation(&_set);
        _snapshot = snap;
        rdna4rs_diff_destroy(&diff);
    }
    pthread_mutex_unlock(&_mu);
}

- (void)requestResidency {
    pthread_mutex_lock(&_mu);
    rdna4rs_request_residency(&_set);
    pthread_mutex_unlock(&_mu);
}

- (void)endResidency {
    pthread_mutex_lock(&_mu);
    rdna4rs_end_residency(&_set);
    pthread_mutex_unlock(&_mu);
}

- (RDNA4ResidencySnapshot *)rdna4Snapshot {
    pthread_mutex_lock(&_mu);
    RDNA4ResidencySnapshot *s = _snapshot;
    pthread_mutex_unlock(&_mu);
    return s;
}

@end
