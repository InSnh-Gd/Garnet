/*
 * garnet_heaps.m - Production RDNA4Heap & RDNA4HeapBacking ObjC ABI shell over
 * core/gm_memory_pool and garnet_heap_backing.h.
 * Routes Private heaps to DEVICE_LOCAL VRAM and Shared/Managed heaps to cached GTT
 * or budgeted Full-BAR BAR0 VRAM (>= 1.5 MiB Shared non-WS) with OOM fallback.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_heap_backing.h"

@interface RDNA4Heap () {
@public
    gm_heap_span_t *_placeSpans;
    size_t          _placeCount;
    size_t          _placeCap;
    uint64_t        _placeNextId;
}
@end

@implementation RDNA4HeapBacking

- (instancetype)init {
    self = [super init];
    if (self) _handleOpen = YES;
    return self;
}

- (BOOL)rdna4ConsumeHandleOpen {
    BOOL was = _handleOpen;
    _handleOpen = NO;
    return was;
}

- (void)rdna4MarkDetached { _detached = YES; }
- (BOOL)rdna4Detached { return _detached; }

- (instancetype)initWithBuffer:(VkBuffer)buf image:(VkImage)img view:(VkImageView)view {
    self = [super init];
    if (self) {
        _handleOpen = YES;
        _buf = buf;
        _img = img;
        _view = view;
    }
    return self;
}

- (void)destroyHandles {
    if (!RDNA4R.ok) return;
    uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
    if (_img != VK_NULL_HANDLE || _view != VK_NULL_HANDLE) {
        gm_memory_pool_defer_image(&RDNA4P.core, _img, _view, VK_NULL_HANDLE, 0ull, 0u, false, ser);
        _img = VK_NULL_HANDLE;
        _view = VK_NULL_HANDLE;
    }
    if (_buf != VK_NULL_HANDLE) {
        gm_memory_pool_defer_buffer(&RDNA4P.core, _buf, VK_NULL_HANDLE, 0ull, 0u, false, ser);
        _buf = VK_NULL_HANDLE;
    }
}

- (void)dealloc {
    [self destroyHandles];
    if (_mem.mem != VK_NULL_HANDLE) rdna4_mem_free(&_mem);
}

@end

static bool gm_heap_mlx_vram_residency_enabled(void) {
    static bool s_enabled = true;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        s_enabled = gm_mlx_vram_residency_env_enabled(garnet_getenv("GARNET_MLX_VRAM_RESIDENCY"));
    });
    return s_enabled;
}

typedef struct {
    void    *heap_retained;
    uint64_t alloc_id;
} gm_heap_span_retire_t;

static void gm_heap_recompute_placement_used_locked(RDNA4Heap *heap) {
    if (!heap || heap->_type != MTLHeapTypePlacement) return;
    if (heap->_placeCount == 0u) {
        heap->_alloc.used = 0ull;
        return;
    }
    /* Compute merged union of live placement spans so explicit aliasing never double-counts
     * usedSize, while non-overlapping spans sum their requested sizes accurately. */
    uint64_t total = 0ull;
    uint64_t curStart = heap->_placeSpans[0].offset;
    uint64_t curEnd = curStart + heap->_placeSpans[0].req_size;
    for (size_t i = 1u; i < heap->_placeCount; ++i) {
        uint64_t s0 = heap->_placeSpans[i].offset;
        uint64_t s1 = s0 + heap->_placeSpans[i].req_size;
        if (s0 <= curEnd) {
            if (s1 > curEnd) curEnd = s1;
        } else {
            total += (curEnd - curStart);
            curStart = s0;
            curEnd = s1;
        }
    }
    total += (curEnd - curStart);
    if (total > (uint64_t)heap->_size) total = (uint64_t)heap->_size;
    heap->_alloc.used = total;
}

static uint64_t gm_heap_placement_max_avail_locked(const RDNA4Heap *heap, uint64_t align) {
    if (!heap || !gm_is_pow2_u64(align)) return 0ull;
    uint64_t best = 0ull;
    uint64_t cursor = 0ull;
    for (size_t i = 0u; i <= heap->_placeCount; ++i) {
        uint64_t limit = (i < heap->_placeCount) ? heap->_placeSpans[i].offset : (uint64_t)heap->_size;
        uint64_t cand = gm_align_up_u64(cursor, align);
        if ((cand != 0ull || cursor == 0ull) && cand < limit) {
            uint64_t gap = limit - cand;
            if (gap > best) best = gap;
        }
        if (i < heap->_placeCount) {
            uint64_t end = heap->_placeSpans[i].offset + heap->_placeSpans[i].size;
            if (end > cursor) cursor = end;
        }
    }
    return best;
}

static void gm_heap_span_retire_cb(void *arg) {
    gm_heap_span_retire_t *ctx = (gm_heap_span_retire_t *)arg;
    if (!ctx) return;
    RDNA4Heap *heap = (__bridge_transfer RDNA4Heap *)ctx->heap_retained;
    if (heap && ctx->alloc_id) {
        [heap rdna4Free:ctx->alloc_id];
    }
    free(ctx);
}

GARNET_INTERNAL void rdna4_heap_defer_span_free(RDNA4Heap *heap, uint64_t allocId, uint64_t retireSerial) {
    if (!heap || !allocId) return;
    gm_heap_span_retire_t *ctx = (gm_heap_span_retire_t *)malloc(sizeof(*ctx));
    if (!ctx) {
        pthread_mutex_lock(&heap->_allocMu);
        gm_heap_alloc_free(&heap->_alloc, allocId);
        pthread_mutex_unlock(&heap->_allocMu);
        return;
    }
    ctx->heap_retained = (void *)CFBridgingRetain(heap);
    ctx->alloc_id = allocId;
    gm_memory_pool_defer_callback(&RDNA4P.core, gm_heap_span_retire_cb, ctx, retireSerial);
}

static BOOL gm_heap_alloc_backing(const gm_heap_placement_t *plan, uint64_t fallbackSize,
                                  RDNA4Mem *outMem, gm_heap_placement_t *effPlanOut) {
    if (!plan || !plan->valid || plan->mem_type < 0 || !outMem) return NO;
    gm_heap_placement_t eff = *plan;
    VkMemoryRequirements mr = {
        .size = (VkDeviceSize)(plan->rounded_size ? plan->rounded_size : fallbackSize),
        .alignment = 4096u,
        .memoryTypeBits = 1u << (uint32_t)plan->mem_type,
    };
    RDNA4Mem fresh;
    memset(&fresh, 0, sizeof(fresh));
    BOOL ok = (rdna4_mem_alloc((uint32_t)plan->mem_type, mr, plan->host_visible ? YES : NO,
                               YES, VK_NULL_HANDLE, VK_NULL_HANDLE, &fresh) == VK_SUCCESS &&
               fresh.mem != VK_NULL_HANDLE);
    if (!ok && plan->fallback_mem_type >= 0 && plan->fallback_mem_type != plan->mem_type) {
        VkMemoryRequirements fbMr = mr;
        fbMr.memoryTypeBits = 1u << (uint32_t)plan->fallback_mem_type;
        memset(&fresh, 0, sizeof(fresh));
        ok = (rdna4_mem_alloc((uint32_t)plan->fallback_mem_type, fbMr, plan->host_visible ? YES : NO,
                              YES, VK_NULL_HANDLE, VK_NULL_HANDLE, &fresh) == VK_SUCCESS &&
              fresh.mem != VK_NULL_HANDLE);
        if (ok) eff.mem_type = plan->fallback_mem_type;
    }
    if (!ok) return NO;
    if (!rdna4_mem_zero_reused(&fresh)) {
        rdna4_mem_free(&fresh);
        return NO;
    }
    eff.use_device_local_vram = fresh.devLocal ? true : false;
    *outMem = fresh;
    if (effPlanOut) *effPlanOut = eff;
    return YES;
}

@implementation RDNA4Heap

+ (void)load {
    const char *n[] = { "MTLHeap", "MTLHeapSPI", "MTLAllocation" };
    rdna4_add_protocols(self, n, sizeof(n) / sizeof(n[0]), "RDNA4Heap");
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)desc {
    self = [super init];
    if (!self) return nil;
    pthread_mutex_init(&_allocMu, NULL);
    gm_fast_mutex_init(&_membersMu, GM_LOCK_RANK_POOL, "heap_members_mu");
    gm_heap_alloc_init(&_alloc, 0ull);
    gm_heap_alias_gate_init(&_aliasGate);
    if (!desc || desc.size == 0u ||
        (desc.type != MTLHeapTypeAutomatic && desc.type != MTLHeapTypePlacement) ||
        desc.storageMode == MTLStorageModeMemoryless || desc.storageMode > MTLStorageModePrivate ||
        desc.hazardTrackingMode > MTLHazardTrackingModeTracked) {
        RDNA4LOG_WARN("newHeapWithDescriptor: NIL: invalid descriptor (size=%lu type=%lu storage=%lu hazard=%lu)",
                      desc ? (unsigned long)desc.size : 0ul,
                      desc ? (unsigned long)desc.type : 0ul,
                      desc ? (unsigned long)desc.storageMode : 0ul,
                      desc ? (unsigned long)desc.hazardTrackingMode : 0ul);
        return nil;
    }
    _dev = dev;
    _size = desc.size;
    _sm = desc.storageMode;
    _cm = desc.cpuCacheMode;
    _hz = desc.hazardTrackingMode ? desc.hazardTrackingMode : MTLHazardTrackingModeUntracked;
    _type = desc.type;
    _lbl = nil;
    _members = [NSHashTable weakObjectsHashTable];
    _liveTextures = [NSHashTable hashTableWithOptions:
        NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality];
    atomic_init(&_liveTextureCount, 0u);
    _purgeState = GM_PURGEABLE_NON_VOLATILE;
    gm_heap_alloc_init(&_alloc, (uint64_t)_size);
    _hb = [RDNA4HeapBacking new];

    /* Allocate Vulkan backing memory using budgeted Full-BAR placement with OOM fallback. */
    if (RDNA4R.ok && _size > 0) {
        uint64_t vramUsed = atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire);
        gm_heap_placement_t plan = gm_heap_plan_placement_mlx(
            &RDNA4R.coreDev, vramUsed, (uint32_t)_sm, (uint32_t)_type, (uint64_t)_size,
            gm_heap_mlx_vram_residency_enabled());
        gm_heap_placement_t effPlan = plan;
        if (!gm_heap_alloc_backing(&plan, (uint64_t)_size, &_backing, &effPlan)) {
            return nil;
        }
        _placement = effPlan;
        _hb->_mem = _backing;
    }
    return self;
}

- (void)dealloc {
    if (_hb && _hb->_mem.mem != VK_NULL_HANDLE) {
        _hb->_mem.mem = VK_NULL_HANDLE; /* Ownership stays with _backing below */
    }
    if (_backing.mem != VK_NULL_HANDLE) rdna4_mem_free(&_backing);
    pthread_mutex_lock(&_allocMu);
    free(_placeSpans);
    _placeSpans = NULL;
    _placeCount = 0u;
    _placeCap = 0u;
    gm_heap_alias_gate_destroy(&_aliasGate);
    gm_heap_alloc_destroy(&_alloc);
    pthread_mutex_unlock(&_allocMu);
    pthread_mutex_destroy(&_allocMu);
    gm_fast_mutex_destroy(&_membersMu);
}

- (MTLHeapType)type { return (MTLHeapType)_type; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)_sm; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)_cm; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)_hz; }
- (MTLResourceOptions)resourceOptions { return (_sm << 4) | _cm | (_hz << 8); }
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
- (NSUInteger)protectionOptions { return 0u; }
- (uint64_t)gpuAddress { return 0ull; }
- (uint64_t)memoryPoolId { return 0ull; }
- (NSString *)formattedDescription:(NSUInteger)indent {
    (void)indent;
    return [NSString stringWithFormat:@"<RDNA4Heap: %p> size %lu used %lu type %lu storage %lu cache %lu hazard %lu label %@",
            (__bridge void *)self, (unsigned long)_size, (unsigned long)[self usedSize],
            (unsigned long)_type, (unsigned long)_sm, (unsigned long)_cm, (unsigned long)_hz, _lbl];
}
- (void)doesNotRecognizeSelector:(SEL)sel {
    RDNA4LOG_ERR("UNRECOGNIZED selector %s on RDNA4Heap", sel_getName(sel));
    [super doesNotRecognizeSelector:sel];
}
- (NSUInteger)currentAllocatedSize {
    if (_purgeState == GM_PURGEABLE_EMPTY && _backing.mem == VK_NULL_HANDLE) return 0u;
    return _backing.size ? (NSUInteger)_backing.size : _size;
}
- (NSUInteger)allocatedSize { return [self currentAllocatedSize]; }
- (NSUInteger)usedSize {
    pthread_mutex_lock(&_allocMu);
    NSUInteger used = (NSUInteger)_alloc.used;
    pthread_mutex_unlock(&_allocMu);
    return used;
}
- (NSUInteger)size { return _size; }
- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)labelText { _lbl = [labelText copy]; }

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    uint64_t al = alignment ? (uint64_t)alignment : 1ull;
    pthread_mutex_lock(&_allocMu);
    NSUInteger avail = (_type == MTLHeapTypePlacement)
        ? (NSUInteger)gm_heap_placement_max_avail_locked(self, al)
        : (NSUInteger)gm_heap_alloc_max_avail(&_alloc, al);
    pthread_mutex_unlock(&_allocMu);
    return avail;
}

- (BOOL)rdna4EnsureBackingReady {
    if (_backing.mem != VK_NULL_HANDLE) return YES;
    if (!RDNA4R.ok || _size == 0u) return NO;
    if (_purgeState == GM_PURGEABLE_EMPTY) return NO;
    pthread_mutex_lock(&_allocMu);
    if (_backing.mem != VK_NULL_HANDLE) {
        pthread_mutex_unlock(&_allocMu);
        return YES;
    }
    gm_heap_placement_t plan = _placement;
    if (!plan.valid || plan.mem_type < 0) {
        uint64_t vramUsed = atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire);
        plan = gm_heap_plan_placement_mlx(&RDNA4R.coreDev, vramUsed,
                                          (uint32_t)_sm, (uint32_t)_type, (uint64_t)_size,
                                          gm_heap_mlx_vram_residency_enabled());
    }
    RDNA4Mem fresh;
    memset(&fresh, 0, sizeof(fresh));
    gm_heap_placement_t effPlan = plan;
    BOOL ok = gm_heap_alloc_backing(&plan, (uint64_t)_size, &fresh, &effPlan);
    if (ok) {
        _placement = effPlan;
        _backing = fresh;
        if (_hb) _hb->_mem = _backing;
    }
    pthread_mutex_unlock(&_allocMu);
    return ok;
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    uint32_t cur = (uint32_t)_purgeState;
    uint32_t prev = gm_heap_set_purgeable(&cur, (uint32_t)state);
    _purgeState = (NSUInteger)cur;
    if (state == MTLPurgeableStateEmpty) {
        /* Reap completed deferred span frees first so idle automatic heaps release VRAM immediately. */
        gm_memory_pool_reap(&RDNA4P.core,
                            atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                            rdna4_now());
        RDNA4Mem toFree;
        memset(&toFree, 0, sizeof(toFree));
        pthread_mutex_lock(&_allocMu);
        if (_type == MTLHeapTypeAutomatic && _alloc.count == 0u && _backing.mem != VK_NULL_HANDLE) {
            toFree = _backing;
            memset(&_backing, 0, sizeof(_backing));
            gm_heap_alloc_reset_high_water(&_alloc);
            if (_hb) _hb->_mem.mem = VK_NULL_HANDLE;
        }
        pthread_mutex_unlock(&_allocMu);
        if (toFree.mem != VK_NULL_HANDLE) {
            rdna4_mem_free(&toFree);
        }
    }
    return (MTLPurgeableState)prev;
}

- (void)rdna4TrackResource:(id)resource {
    if (!resource) return;
    @autoreleasepool {
        {
            GM_FAST_MUTEX_GUARD(_gm_heap_lock, &_membersMu);
            [_members addObject:resource];
            if ([resource isKindOfClass:RDNA4Texture.class]) {
                [_liveTextures addObject:resource];
                atomic_fetch_add_explicit(&_liveTextureCount, 1u, memory_order_release);
            }
        }
    }
}

- (void)rdna4UntrackTexture {
    /* ARC clears weak NSHashTable entries on -dealloc; never message the deallocating texture. */
    uint32_t cur = atomic_load_explicit(&_liveTextureCount, memory_order_acquire);
    while (cur > 0u &&
           !atomic_compare_exchange_weak_explicit(&_liveTextureCount, &cur, cur - 1u,
                                                   memory_order_acq_rel, memory_order_acquire)) {}
}

- (BOOL)rdna4HasLiveTextures {
    return atomic_load_explicit(&_liveTextureCount, memory_order_acquire) > 0u;
}

- (NSArray *)rdna4LiveTextures {
    NSArray *snapshot = nil;
    @autoreleasepool {
        {
            GM_FAST_MUTEX_GUARD(_gm_heap_lock, &_membersMu);
            snapshot = _liveTextures.allObjects;
        }
    }
    return snapshot;
}

- (NSArray *)rdna4LiveResources {
    NSArray *snapshot = nil;
    @autoreleasepool {
        {
            GM_FAST_MUTEX_GUARD(_gm_heap_lock, &_membersMu);
            snapshot = _members.allObjects;
        }
    }
    return snapshot;
}

- (BOOL)rdna4Block:(uint64_t)block offset:(NSUInteger)off size:(NSUInteger)sz aliases:(id)other {
    if (!block || !other || !sz) return NO;
    if (![other respondsToSelector:@selector(heap)] || [other heap] != self) return NO;
    NSUInteger oOff = [other respondsToSelector:@selector(heapOffset)] ? [other heapOffset] : 0u;
    NSUInteger oSz = [other respondsToSelector:@selector(allocatedSize)] ? [other allocatedSize] : 0u;
    if (!oSz) return NO;
    return (off < oOff + oSz) && (oOff < off + sz);
}

- (void)rdna4CloseBackingHandle:(uint64_t)block {
    (void)block;
}

- (uint64_t)rdna4TrackPlacementOffset:(uint64_t)offset extent:(uint64_t)extent reqSize:(uint64_t)reqSize {
    if (_type != MTLHeapTypePlacement || !reqSize) return 0ull;
    pthread_mutex_lock(&_allocMu);
    if (_placeCount == _placeCap) {
        size_t nc = _placeCap ? _placeCap * 2u : 16u;
        gm_heap_span_t *ns = (gm_heap_span_t *)realloc(_placeSpans, nc * sizeof(*ns));
        if (!ns) {
            pthread_mutex_unlock(&_allocMu);
            return 0ull;
        }
        _placeSpans = ns;
        _placeCap = nc;
    }
    uint64_t pid = ++_placeNextId;
    gm_heap_span_t sp = {
        .offset = offset,
        .size = extent ? extent : reqSize,
        .req_size = reqSize,
        .id = pid,
    };
    size_t idx = 0u;
    while (idx < _placeCount && _placeSpans[idx].offset <= offset) idx++;
    if (idx < _placeCount) {
        memmove(&_placeSpans[idx + 1u], &_placeSpans[idx], (_placeCount - idx) * sizeof(*_placeSpans));
    }
    _placeSpans[idx] = sp;
    _placeCount++;
    gm_heap_recompute_placement_used_locked(self);
    pthread_mutex_unlock(&_allocMu);
    return pid;
}

- (void)rdna4Free:(uint64_t)allocId {
    if (!allocId) return;
    RDNA4Mem toFree;
    memset(&toFree, 0, sizeof(toFree));
    pthread_mutex_lock(&_allocMu);
    if (_type == MTLHeapTypePlacement) {
        for (size_t i = 0u; i < _placeCount; ++i) {
            if (_placeSpans[i].id == allocId) {
                if (i + 1u < _placeCount) {
                    memmove(&_placeSpans[i], &_placeSpans[i + 1u],
                            (_placeCount - i - 1u) * sizeof(*_placeSpans));
                }
                _placeCount--;
                gm_heap_recompute_placement_used_locked(self);
                break;
            }
        }
    } else {
        gm_heap_alloc_free(&_alloc, allocId);
        if (_type == MTLHeapTypeAutomatic && _purgeState == GM_PURGEABLE_EMPTY &&
            _alloc.count == 0u && _backing.mem != VK_NULL_HANDLE) {
            toFree = _backing;
            memset(&_backing, 0, sizeof(_backing));
            gm_heap_alloc_reset_high_water(&_alloc);
            if (_hb) _hb->_mem.mem = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&_allocMu);
    if (toFree.mem != VK_NULL_HANDLE) {
        rdna4_mem_free(&toFree);
    }
}

- (void)rdna4UseHeapAcquire {
    gm_heap_alias_gate_acquire(&_aliasGate);
}

- (void)rdna4UseHeapRelease {
    if (!gm_heap_alias_gate_release_begin(&_aliasGate)) return;
    uint64_t *ids = NULL;
    size_t count = 0u;
    pthread_mutex_lock(&_allocMu);
    (void)gm_heap_alias_gate_take_deferred_locked(&_aliasGate, &ids, &count);
    pthread_mutex_unlock(&_allocMu);
    for (size_t i = 0u; i < count; ++i) {
        if (ids[i]) [self rdna4Free:ids[i]];
    }
    free(ids);
}

- (void)rdna4ReleaseAliasSpan:(uint64_t)allocId immediateIfIdle:(BOOL)immediate {
    if (!allocId) return;
    pthread_mutex_lock(&_allocMu);
    bool deferred = gm_heap_alias_gate_try_defer_locked(&_aliasGate, allocId);
    pthread_mutex_unlock(&_allocMu);
    if (deferred) return;
    if (immediate) {
        [self rdna4Free:allocId];
    } else {
        uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
        rdna4_heap_defer_span_free(self, allocId, ser);
    }
}

- (void)rdna4AbandonBacking:(uint64_t)lease {
    [self rdna4Free:lease];
}

- (BOOL)rdna4ReserveRequirements:(VkMemoryRequirements)mr offset:(NSUInteger *)offOut id:(uint64_t *)idOut {
    if (!offOut || !idOut || !mr.size || _backing.mem == VK_NULL_HANDLE) return NO;
    uint64_t align = mr.alignment ? (uint64_t)mr.alignment : 4096ull;
    pthread_mutex_lock(&_allocMu);
    uint64_t avail = gm_heap_alloc_max_avail(&_alloc, align);
    pthread_mutex_unlock(&_allocMu);
    if (avail < (uint64_t)mr.size) return NO;
    *offOut = 0u;
    *idOut = 0ull;
    return YES;
}

- (BOOL)rdna4AcquireBackingForBuffer:(VkBuffer)buf image:(VkImage)img requirements:(VkMemoryRequirements)mr
                           dedicated:(BOOL)dedicated hostImport:(BOOL)hostImport
                                 mem:(VkDeviceMemory *)memOut offset:(uint64_t *)offOut
                                 map:(uint8_t **)mapOut block:(uint64_t *)blockOut
                               lease:(uint64_t *)leaseOut rangeSize:(uint64_t *)rangeOut error:(NSError **)err {
    (void)buf; (void)img; (void)dedicated; (void)hostImport;
    if (![self rdna4EnsureBackingReady] || !mr.size) {
        if (err) *err = rdna4_err(142, @"heap has no Vulkan backing memory");
        return NO;
    }
    if (_placement.mem_type < 0 || _placement.mem_type >= 32 ||
        (mr.memoryTypeBits & (1u << (uint32_t)_placement.mem_type)) == 0u) {
        if (err) *err = rdna4_err(142, @"resource memoryTypeBits incompatible with heap backing memory type");
        return NO;
    }
    uint64_t off = 0ull, aid = 0ull;
    uint64_t align = mr.alignment ? (uint64_t)mr.alignment : 4096ull;
    uint64_t gran = RDNA4R.ok ? (uint64_t)RDNA4R.lim.bufferImageGranularity : 1ull;
    if (gran > align) align = gran;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void *mapBase = NULL;
    pthread_mutex_lock(&_allocMu);
    bool ok = (_backing.mem != VK_NULL_HANDLE) &&
              gm_heap_alloc_ext(&_alloc, (uint64_t)mr.size, (uint64_t)mr.size, align, &off, &aid);
    if (ok && aid) {
        mem = _backing.mem;
        mapBase = _backing.map;
    }
    pthread_mutex_unlock(&_allocMu);
    if (!ok || !aid) {
        gm_memory_pool_reap(&RDNA4P.core,
                            atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                            rdna4_now());
        pthread_mutex_lock(&_allocMu);
        ok = (_backing.mem != VK_NULL_HANDLE) &&
             gm_heap_alloc_ext(&_alloc, (uint64_t)mr.size, (uint64_t)mr.size, align, &off, &aid);
        if (ok && aid) {
            mem = _backing.mem;
            mapBase = _backing.map;
        }
        pthread_mutex_unlock(&_allocMu);
    }
    if (!ok || !aid || mem == VK_NULL_HANDLE) {
        if (err) *err = rdna4_err(142, @"heap backing exhausted");
        return NO;
    }
    if (memOut) *memOut = mem;
    if (offOut) *offOut = off;
    if (mapOut) *mapOut = mapBase ? ((uint8_t *)mapBase + off) : NULL;
    if (blockOut) *blockOut = aid;
    if (leaseOut) *leaseOut = aid;
    if (rangeOut) *rangeOut = (uint64_t)mr.size;
    return YES;
}

- (BOOL)rdna4AcquirePlacementBackingForBuffer:(VkBuffer)buf image:(VkImage)img requirements:(VkMemoryRequirements)mr
                                       offset:(NSUInteger)offset hostImport:(BOOL)hostImport
                            requiresDedicated:(BOOL)requiresDedicated
                                          mem:(VkDeviceMemory *)memOut offset:(uint64_t *)offOut
                                          map:(uint8_t **)mapOut block:(uint64_t *)blockOut
                                        lease:(uint64_t *)leaseOut rangeSize:(uint64_t *)rangeOut error:(NSError **)err {
    (void)buf; (void)img; (void)hostImport;
    if (_type != MTLHeapTypePlacement || requiresDedicated || _backing.mem == VK_NULL_HANDLE ||
        !gm_heap_validate_placement_range((uint64_t)_size, (uint64_t)offset, (uint64_t)mr.size,
                                          (uint64_t)(mr.alignment ?: 1u), 1ull) ||
        _backing.mt >= 32u || (mr.memoryTypeBits & (1u << _backing.mt)) == 0u) {
        if (err) *err = rdna4_err(142, @"placement heap offset or alignment invalid");
        return NO;
    }
    uint64_t pid = [self rdna4TrackPlacementOffset:(uint64_t)offset extent:(uint64_t)mr.size reqSize:(uint64_t)mr.size];
    if (memOut) *memOut = _backing.mem;
    if (offOut) *offOut = (uint64_t)offset;
    if (mapOut) *mapOut = _backing.map ? ((uint8_t *)_backing.map + offset) : NULL;
    if (blockOut) *blockOut = pid ?: 1ull;
    if (leaseOut) *leaseOut = pid;
    if (rangeOut) *rangeOut = (uint64_t)mr.size;
    return YES;
}

- (BOOL)rdna4BindSucceeded:(uint64_t)block lease:(uint64_t)lease owner:(id)owner {
    (void)block; (void)lease; (void)owner;
    return YES;
}

- (void)rdna4DetachBacking:(id)backing block:(uint64_t)block lease:(uint64_t)lease {
    (void)block;
    if (backing && [backing respondsToSelector:@selector(destroyHandles)]) {
        [backing destroyHandles];
    }
    if (lease) {
        uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
        rdna4_heap_defer_span_free(self, lease, ser);
    }
}

- (void)rdna4EvictRetiredBlocksLocked {
    rdna4dc_caps caps = rdna4_device_caps();
    NSArray *snapshot = nil;
    @autoreleasepool {
        {
            GM_FAST_MUTEX_GUARD(_gm_heap_lock, &_membersMu);
            snapshot = _members.allObjects;
        }
    }
    (void)snapshot;
    int action = 0;
    if (rdna4hb_should_recover_space(action, _hz == (unsigned)MTLHazardTrackingModeTracked ? 1 : 0)) {
        uint64_t softCap = rdna4hb_recovery_soft_cap((uint64_t)_size, caps.allocation_budget, action);
        (void)softCap;
    }
    (void)rdna4hb_evict_candidate;
    (void)rdna4hb_finalized_retired;
}

- (BOOL)gmValidateStorage:(uint32_t)reqSm cpuCache:(uint32_t)reqCm hazard:(uint32_t)reqHz
                hasOffset:(BOOL)hasOffset isTexture:(BOOL)isTexture what:(const char *)what GM_OBJC_DIRECT {
    if (!gm_heap_validate_resource_options((uint32_t)_type, (uint32_t)_sm, (uint32_t)_cm, (uint32_t)_hz,
                                           reqSm, reqCm, reqHz, hasOffset ? true : false,
                                           isTexture ? true : false)) {
        RDNA4LOG_WARN("heap %s NIL: type=%lu hasOffset=%d req(sm=%u cm=%u hz=%u) heap(sm=%lu cm=%lu hz=%lu)",
                      what, (unsigned long)_type, hasOffset ? 1 : 0, reqSm, reqCm, reqHz,
                      (unsigned long)_sm, (unsigned long)_cm, (unsigned long)_hz);
        return NO;
    }
    return YES;
}

- (BOOL)gmValidateOptions:(MTLResourceOptions)options hasOffset:(BOOL)hasOffset
                isTexture:(BOOL)isTexture what:(const char *)what GM_OBJC_DIRECT {
    MTLResourceOptions pub = options & ~RDNA4_OPT_INTERNAL_MASK;
    return [self gmValidateStorage:(uint32_t)((pub >> 4) & 0xfu)
                          cpuCache:(uint32_t)(pub & 0xfu)
                            hazard:(uint32_t)((pub >> 8) & 0x3u)
                         hasOffset:hasOffset isTexture:isTexture what:what];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    if (![self gmValidateOptions:options hasOffset:NO isTexture:NO what:"newBufferWithLength:options:"])
        return nil;
    if (length == 0u || length > _size) {
        RDNA4LOG_WARN("heap newBufferWithLength:options: NIL: length=%lu heapSize=%lu",
                      (unsigned long)length, (unsigned long)_size);
        return nil;
    }
    MTLResourceOptions eff = ((options & ~RDNA4_OPT_INTERNAL_MASK) & ~(MTLResourceOptions)0x3ffu) |
                             ((MTLResourceOptions)_sm << 4) | (MTLResourceOptions)_cm |
                             ((MTLResourceOptions)_hz << 8);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:_dev length:length options:eff
                                                        bytes:NULL noCopy:NO readOnly:NO heap:self];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
                              offset:(NSUInteger)offset {
    if (![self gmValidateOptions:options hasOffset:YES isTexture:NO what:"newBufferWithLength:options:offset:"])
        return nil;
    uint64_t gran = (RDNA4R.ok && RDNA4R.lim.bufferImageGranularity)
        ? (uint64_t)RDNA4R.lim.bufferImageGranularity : 1ull;
    if (!gm_heap_validate_placement_range((uint64_t)_size, (uint64_t)offset, (uint64_t)length, 256ull, gran)) {
        RDNA4LOG_WARN("placement heap newBufferWithLength:options:offset: NIL: length=%lu offset=%lu heapSize=%lu gran=%llu",
                      (unsigned long)length, (unsigned long)offset, (unsigned long)_size,
                      (unsigned long long)gran);
        return nil;
    }
    MTLResourceOptions eff = ((options & ~RDNA4_OPT_INTERNAL_MASK) & ~(MTLResourceOptions)0x3ffu) |
                             ((MTLResourceOptions)_sm << 4) | (MTLResourceOptions)_cm |
                             ((MTLResourceOptions)_hz << 8);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:_dev length:length options:eff
                                                         heap:self placementOffset:offset];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
                            atOffset:(NSUInteger)offset {
    return [self newBufferWithLength:length options:options offset:offset];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!desc) return nil;
    if (![self gmValidateStorage:(uint32_t)desc.storageMode
                        cpuCache:(uint32_t)desc.cpuCacheMode
                          hazard:(uint32_t)desc.hazardTrackingMode
                       hasOffset:NO isTexture:YES what:"newTextureWithDescriptor:"])
        return nil;
    MTLTextureDescriptor *copy = [desc copy];
    copy.storageMode = (MTLStorageMode)_sm;
    copy.cpuCacheMode = (MTLCPUCacheMode)_cm;
    copy.hazardTrackingMode = (MTLHazardTrackingMode)_hz;
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithDevice:_dev descriptor:copy heap:self error:NULL];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    if (!desc) return nil;
    if (![self gmValidateStorage:(uint32_t)desc.storageMode
                        cpuCache:(uint32_t)desc.cpuCacheMode
                          hazard:(uint32_t)desc.hazardTrackingMode
                       hasOffset:YES isTexture:YES what:"newTextureWithDescriptor:offset:"])
        return nil;
    uint64_t gran = (RDNA4R.ok && RDNA4R.lim.bufferImageGranularity)
        ? (uint64_t)RDNA4R.lim.bufferImageGranularity : 1ull;
    if (!gm_heap_validate_placement_range((uint64_t)_size, (uint64_t)offset, 1ull, 1ull, gran)) {
        RDNA4LOG_WARN("placement heap newTextureWithDescriptor:offset: NIL: offset=%lu heapSize=%lu gran=%llu",
                      (unsigned long)offset, (unsigned long)_size, (unsigned long long)gran);
        return nil;
    }
    MTLTextureDescriptor *copy = [desc copy];
    copy.storageMode = (MTLStorageMode)_sm;
    copy.cpuCacheMode = (MTLCPUCacheMode)_cm;
    copy.hazardTrackingMode = (MTLHazardTrackingMode)_hz;
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithDevice:_dev descriptor:copy heap:self
                                                placementOffset:offset error:NULL];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc atOffset:(NSUInteger)offset {
    return [self newTextureWithDescriptor:desc offset:offset];
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    if (!RDNA4R.ok) return (MTLSizeAndAlign){ 0, 1 };
    NSError *error = nil;
    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, YES, &plan, &error))
        return (MTLSizeAndAlign){ 0, 1 };
    VkImage image = VK_NULL_HANDLE;
    if (!RDNA4R.coreDev.vk.create_image ||
        RDNA4R.coreDev.vk.create_image(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS)
        return (MTLSizeAndAlign){ 0, 1 };
    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, NULL, YES);
    if (RDNA4R.coreDev.vk.destroy_image) RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, image, NULL);
    uint64_t sz = 0, al = 0;
    if (!rdna4ha_query_extent(mr.size, mr.alignment, RDNA4R.lim.bufferImageGranularity,
                              0, 1ull, &sz, &al))
        return (MTLSizeAndAlign){ 0, 1 };
    return (MTLSizeAndAlign){ (NSUInteger)sz, (NSUInteger)al };
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size {
    return rdna4_rt_heap_new_as_with_size(self, _dev, size, NO, 0);
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset {
    return rdna4_rt_heap_new_as_with_size(self, _dev, size, YES, offset);
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size atOffset:(NSUInteger)offset {
    return rdna4_rt_heap_new_as_with_size(self, _dev, size, YES, offset);
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d {
    return rdna4_rt_heap_new_as_with_descriptor(self, _dev, d, NO, 0);
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d offset:(NSUInteger)offset {
    return rdna4_rt_heap_new_as_with_descriptor(self, _dev, d, YES, offset);
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d atOffset:(NSUInteger)offset {
    return rdna4_rt_heap_new_as_with_descriptor(self, _dev, d, YES, offset);
}

@end
