/*
 * garnet_heaps.m - Production RDNA4Heap & RDNA4HeapBacking ObjC ABI shell over
 * core/gm_memory_pool and garnet_heap_backing.h.
 * Routes MTLHeapTypeAutomatic Private heaps strictly to DEVICE_LOCAL VRAM and
 * Shared/Managed heaps strictly to cached GTT (never global WC ReBAR CPU reads).
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_heap_backing.h"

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

typedef struct {
    void    *heap_retained;
    uint64_t alloc_id;
} gm_heap_span_retire_t;

static void gm_heap_span_retire_cb(void *arg) {
    gm_heap_span_retire_t *ctx = (gm_heap_span_retire_t *)arg;
    if (!ctx) return;
    RDNA4Heap *heap = (__bridge_transfer RDNA4Heap *)ctx->heap_retained;
    if (heap && ctx->alloc_id) {
        pthread_mutex_lock(&heap->_allocMu);
        gm_heap_alloc_free(&heap->_alloc, ctx->alloc_id);
        pthread_mutex_unlock(&heap->_allocMu);
    }
    free(ctx);
}

GARNET_INTERNAL void rdna4_heap_defer_span_free(RDNA4Heap *heap, uint64_t allocId, uint64_t retireSerial) {
    if (!heap || !allocId) return;
    uint64_t done = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    if (retireSerial <= done) {
        pthread_mutex_lock(&heap->_allocMu);
        gm_heap_alloc_free(&heap->_alloc, allocId);
        pthread_mutex_unlock(&heap->_allocMu);
        return;
    }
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

@implementation RDNA4Heap

+ (void)load {
    const char *n[] = { "MTLHeap", "MTLHeapSPI", "MTLAllocation" };
    rdna4_add_protocols(self, n, sizeof(n) / sizeof(n[0]), "RDNA4Heap");
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)desc {
    self = [super init];
    if (!self) return nil;
    pthread_mutex_init(&_allocMu, NULL);
    _dev = dev;
    _size = desc.size;
    _sm = desc.storageMode;
    _cm = desc.cpuCacheMode;
    _hz = desc.hazardTrackingMode;
    _type = desc.type;
    _lbl = nil;
    _members = [NSHashTable weakObjectsHashTable];
    _purgeState = GM_PURGEABLE_NON_VOLATILE;
    gm_heap_alloc_init(&_alloc, (uint64_t)_size);
    _hb = [RDNA4HeapBacking new];

    /* Allocate Vulkan backing memory: Private -> DEVICE_LOCAL VRAM, Shared/Managed -> cached GTT. */
    if (RDNA4R.ok && _size > 0) {
        gm_heap_placement_t plan = gm_heap_plan_placement(&RDNA4R.coreDev, (uint32_t)_sm,
                                                          (uint32_t)_type, (uint64_t)_size);
        _placement = plan;
        if (!plan.valid || plan.mem_type < 0) return nil;
        VkMemoryRequirements mr = {
            .size = (VkDeviceSize)(plan.rounded_size ? plan.rounded_size : (uint64_t)_size),
            .alignment = 4096u,
            .memoryTypeBits = 1u << (uint32_t)plan.mem_type,
        };
        if (rdna4_mem_alloc((uint32_t)plan.mem_type, mr, plan.host_visible ? YES : NO,
                            YES, VK_NULL_HANDLE, VK_NULL_HANDLE, &_backing) != VK_SUCCESS ||
            _backing.mem == VK_NULL_HANDLE) {
            return nil;
        }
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
    gm_heap_alloc_destroy(&_alloc);
    pthread_mutex_unlock(&_allocMu);
    pthread_mutex_destroy(&_allocMu);
}

- (MTLHeapType)type { return (MTLHeapType)_type; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)_sm; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)_cm; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)_hz; }
- (MTLResourceOptions)resourceOptions { return (_sm << 4) | _cm | (_hz << 8); }
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
- (uint64_t)gpuAddress { return 0ull; }
- (NSUInteger)currentAllocatedSize { return _backing.size ? (NSUInteger)_backing.size : _size; }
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
    pthread_mutex_lock(&_allocMu);
    NSUInteger avail = (NSUInteger)gm_heap_alloc_max_avail(&_alloc, (uint64_t)alignment);
    pthread_mutex_unlock(&_allocMu);
    return avail;
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    uint32_t cur = (uint32_t)_purgeState;
    uint32_t prev = gm_heap_set_purgeable(&cur, (uint32_t)state);
    _purgeState = (NSUInteger)cur;
    return (MTLPurgeableState)prev;
}

- (void)rdna4TrackResource:(id)resource {
    if (!resource) return;
    @autoreleasepool {
        @synchronized (self) {
            [_members addObject:resource];
        }
    }
}

- (void)rdna4EvictRetiredBlocksLocked {
    rdna4dc_caps caps = rdna4_device_caps();
    NSArray *snapshot = nil;
    @autoreleasepool {
        @synchronized (self) {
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

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    MTLResourceOptions eff = (options & ~0xf0u) | (_sm << 4);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:_dev length:length options:eff
                                                        bytes:NULL noCopy:NO readOnly:NO heap:self];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
                              offset:(NSUInteger)offset {
    if (_type != MTLHeapTypePlacement || offset > _size || length > _size - offset) return nil;
    MTLResourceOptions eff = (options & ~0xf0u) | (_sm << 4);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:_dev length:length options:eff
                                                         heap:self placementOffset:offset];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
                            atOffset:(NSUInteger)offset {
    return [self newBufferWithLength:length options:options offset:offset];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!desc) return nil;
    MTLTextureDescriptor *copy = [desc copy];
    copy.storageMode = (MTLStorageMode)_sm;
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithDevice:_dev descriptor:copy heap:self error:NULL];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    if (_type != MTLHeapTypePlacement || !desc || offset >= _size) return nil;
    MTLTextureDescriptor *copy = [desc copy];
    copy.storageMode = (MTLStorageMode)_sm;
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
    return [self newAccelerationStructureWithSize:size offset:0];
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset {
    (void)offset;
    return [_dev respondsToSelector:@selector(newAccelerationStructureWithSize:)]
        ? [_dev newAccelerationStructureWithSize:size] : nil;
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d {
    return [self newAccelerationStructureWithDescriptor:d offset:0];
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d offset:(NSUInteger)offset {
    (void)offset;
    return [_dev respondsToSelector:@selector(newAccelerationStructureWithDescriptor:)]
        ? [_dev newAccelerationStructureWithDescriptor:d] : nil;
}

@end
