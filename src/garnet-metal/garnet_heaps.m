/*
 * garnet_heaps.m - Thin ObjC ABI shell for RDNA4Heap & RDNA4HeapBacking.
 * Delegates placement strictly to gm_heap_plan_placement: Private Automatic heaps
 * route to DEVICE_LOCAL VRAM (credited to vram_alloc_total), while Shared/Managed
 * Automatic heaps route to cached host-coherent GTT.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"

@implementation RDNA4HeapBacking

- (void)rdna4MarkHandleOpen { _handleOpen = YES; }
- (BOOL)rdna4ConsumeHandleOpen {
    BOOL was = _handleOpen;
    _handleOpen = NO;
    return was;
}
- (void)rdna4MarkDetached { _detached = YES; }
- (BOOL)rdna4Detached { return _detached; }

- (void)dealloc {
    if (_mem.mem != VK_NULL_HANDLE) rdna4_mem_free(&_mem);
}

@end

@implementation RDNA4Heap

- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)desc {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _size = desc.size;
    _sm = desc.storageMode;
    _cm = desc.cpuCacheMode;
    _hz = desc.hazardTrackingMode;
    _type = desc.type;
    _purgeState = GM_PURGEABLE_NON_VOLATILE;
    _members = [NSHashTable weakObjectsHashTable];

    if (RDNA4R.ok) {
        _placement = gm_heap_plan_placement(&RDNA4R.coreDev, (uint32_t)_sm, (uint32_t)_type, (uint64_t)_size);
        if (!_placement.valid) return nil;
        _size = (NSUInteger)_placement.rounded_size;
        gm_heap_alloc_init(&_alloc, (uint64_t)_size);

        if (_placement.use_single_slab && _placement.mem_type >= 0) {
            VkMemoryRequirements mr = { .size = _size, .alignment = GM_HEAP_SIZE_QUANTUM, .memoryTypeBits = UINT32_MAX };
            BOOL dedicated = _placement.use_device_local_vram;
            BOOL requiresDedicated = NO;
            BOOL acquired = (rdna4_mem_alloc((uint32_t)_placement.mem_type, mr,
                                             _placement.host_visible ? YES : NO,
                                             NO, VK_NULL_HANDLE, VK_NULL_HANDLE, &_backing) == VK_SUCCESS);
            if (!acquired && dedicated && !requiresDedicated) {
                acquired = (rdna4_mem_alloc((uint32_t)_placement.mem_type, mr, NO, NO,
                                            VK_NULL_HANDLE, VK_NULL_HANDLE, &_backing) == VK_SUCCESS);
            }
            if (!acquired) return nil;
            _hb = [RDNA4HeapBacking new];
            _hb->_mem = _backing;
        }
    } else {
        gm_heap_alloc_init(&_alloc, (uint64_t)_size);
    }
    return self;
}

- (void)dealloc {
    gm_heap_alloc_destroy(&_alloc);
}

- (MTLHeapType)type { return (MTLHeapType)_type; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)_sm; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)_cm; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)_hz; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)usedSize { return (NSUInteger)_alloc.used; }
- (NSUInteger)size { return _size; }
- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)labelText { _lbl = [labelText copy]; }

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    return (NSUInteger)gm_heap_alloc_max_avail(&_alloc, (uint64_t)alignment);
}

- (NSUInteger)setPurgeableState:(NSUInteger)st {
    uint32_t cur = (uint32_t)_purgeState;
    uint32_t prev = gm_heap_set_purgeable(&cur, (uint32_t)st);
    _purgeState = (NSUInteger)cur;
    return (NSUInteger)prev;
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

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    if (!RDNA4R.ok) return (MTLSizeAndAlign){ 0, 1 };
    NSError *error = nil;
    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, YES, &plan, &error))
        return (MTLSizeAndAlign){ 0, 1 };
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS)
        return (MTLSizeAndAlign){ 0, 1 };
    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, NULL, YES);
    vkDestroyImage(RDNA4R.dev, image, NULL);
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
