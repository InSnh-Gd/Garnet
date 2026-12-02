/*
 * garnet_resources.m - Thin ObjC ABI shell for RDNA4Buffer, memory pool delegation,
 * adaptive dual-copy Managed buffer lifecycle, NoCopy host-import, and Full-BAR
 * GARNET_SHARED_VRAM=1 >64 MiB BAR0 VRAM placement with OOM fallback to cached GTT.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_arguments_internal.h"
#include <sys/mman.h>
#include <unistd.h>

GARNET_INTERNAL RDNA4HeapTimelineState RDNA4HT;
GARNET_INTERNAL RDNA4ImpCacheState RDNA4IC;
GARNET_INTERNAL RDNA4VramSurfState RDNA4VS;

static pthread_mutex_t g_bdaRegMu = PTHREAD_MUTEX_INITIALIZER;
static NSMapTable<NSNumber *, RDNA4Buffer *> *g_bdaBufs = nil;

GARNET_INTERNAL VkResult rdna4_mem_alloc(uint32_t mt, VkMemoryRequirements mr, BOOL map, BOOL zero,
                                         VkBuffer b, VkImage i, RDNA4Mem *m) {
    (void)b; (void)i;
    if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
    memset(m, 0, sizeof(*m));
    VkResult r = gm_memory_pool_alloc(&RDNA4P.core, mt, mr.size, mr.alignment,
                                      map ? true : false, zero ? true : false,
                                      mr.size <= GM_POOL_SUBALLOC_MAX_BYTES, &m->core);
    if (r != VK_SUCCESS) return r;
    m->mem = m->core.mem;
    m->off = m->core.offset;
    m->size = m->core.size;
    m->mt = m->core.mem_type;
    m->map = m->core.mapped;
    m->pooled = m->core.pooled ? YES : NO;
    m->devLocal = m->core.is_device_local ? YES : NO;
    m->hostImported = m->core.is_host_imported ? YES : NO;
    m->readOnly = m->core.is_read_only ? YES : NO;
    atomic_store_explicit(&rdna4_vram_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire),
                          memory_order_release);
    return VK_SUCCESS;
}

GARNET_INTERNAL void rdna4_mem_free(RDNA4Mem *m) {
    if (!m || m->mem == VK_NULL_HANDLE) return;
    gm_memory_pool_free(&RDNA4P.core, &m->core, 0ull);
    memset(m, 0, sizeof(*m));
    atomic_store_explicit(&rdna4_vram_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire),
                          memory_order_release);
}

GARNET_INTERNAL void rdna4_mem_free_deferred(RDNA4Mem *m, uint64_t deferStamp) {
    if (!m || m->mem == VK_NULL_HANDLE) return;
    gm_memory_pool_free(&RDNA4P.core, &m->core, deferStamp);
    memset(m, 0, sizeof(*m));
}

GARNET_INTERNAL VkResult rdna4_import_alloc(const VkMemoryAllocateInfo *ma, VkDeviceMemory *out) {
    if (!RDNA4R.ok || !ma || !out) return VK_ERROR_INITIALIZATION_FAILED;
    return vkAllocateMemory(RDNA4R.dev, ma, NULL, out);
}

GARNET_INTERNAL int rdna4nc_host_readonly(const void *p, NSUInteger len) {
    (void)p; (void)len;
    return 0;
}

GARNET_INTERNAL void *rdna4nc_owned_allocate(uint64_t len, uint64_t hostAlign, uint64_t *span) {
    uint64_t al = gm_is_pow2_u64(hostAlign) ? hostAlign : 4096ull;
    uint64_t bytes = gm_align_up_u64(len ? len : al, al);
    if (!bytes) return NULL;
    void *ptr = NULL;
    if (posix_memalign(&ptr, (size_t)al, (size_t)bytes) != 0) return NULL;
    memset(ptr, 0, (size_t)bytes);
    if (span) *span = bytes;
    return ptr;
}

GARNET_INTERNAL RDNA4Buffer *rdna4_mtl4_lookup_buffer(id dev, uint64_t gpuAddr, VkDeviceSize *outOff) {
    (void)dev;
    if (outOff) *outOff = 0;
    if (!gpuAddr) return nil;
    pthread_mutex_lock(&g_bdaRegMu);
    RDNA4Buffer *found = nil;
    for (NSNumber *baseKey in g_bdaBufs) {
        uint64_t base = baseKey.unsignedLongLongValue;
        RDNA4Buffer *b = [g_bdaBufs objectForKey:baseKey];
        if (b && gpuAddr >= base && gpuAddr < base + b->_len) {
            found = b;
            if (outOff) *outOff = gpuAddr - base;
            break;
        }
    }
    pthread_mutex_unlock(&g_bdaRegMu);
    return found;
}

GARNET_INTERNAL id rdna4_mtl4_indirect_buffer(id dev, uint64_t gpuAddr, uint64_t reqBytes, VkDeviceSize *outOff) {
    VkDeviceSize off = 0;
    RDNA4Buffer *b = rdna4_mtl4_lookup_buffer(dev, gpuAddr, &off);
    if (!b || off > b->_len || reqBytes > b->_len - off) return nil;
    if (outOff) *outOff = off;
    return b;
}

@implementation RDNA4Buffer

- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                         bytes:(const void *)initBytes noCopy:(BOOL)noCopy readOnly:(BOOL)ro
                          heap:(RDNA4Heap *)heap {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _len = len;
    _sm = (opts & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
    _cm = (opts & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift;
    _hz = (opts & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift;
    _hostReadOnly = ro;
    _hpHeap = heap;
    _resUid = rdna4_resource_uid();
    _purgeState = GM_PURGEABLE_NON_VOLATILE;

    gm_memory_pool_account_logical(&RDNA4P.core, (int64_t)len);
    atomic_fetch_add_explicit(&rdna4_alloc_total, (uint64_t)len, memory_order_acq_rel);

    if (!RDNA4R.ok) return self;

    /* Standalone Managed buffers delegate to gm_managed_lifecycle (full-usage cached GTT shadow +
     * adaptive lazy VRAM promotion & 85%/70% hysteresis demotion). */
    if (!heap && !noCopy && _sm == GM_STORAGE_MANAGED) {
        if (gm_managed_buf_create(&RDNA4R.managedMgr, (uint64_t)len,
                                  initBytes != NULL, initBytes, &_managed) == VK_SUCCESS) {
            _hasManaged = YES;
            _buf = _managed.active_buf;
            _va = _managed.active_va;
            _ptr = _managed.contents;
            return self;
        }
    }

    /* Standalone Shared buffers: delegate placement to gm_buffer_plan_shared_placement so
     * Full-BAR + GARNET_SHARED_VRAM=1 tries BAR0 VRAM first even for >64 MiB buffers (e.g. lm_head),
     * falling back to cached GTT only on VK_ERROR_OUT_OF_DEVICE_MEMORY; default (0) and Small-BAR
     * stay strictly on cached GTT. */
    if (!heap && !noCopy && _sm == GM_STORAGE_SHARED) {
        BOOL forceSharedVram = RDNA4R.coreDev.bar.shared_vram_opt_in ? YES : NO;
        gm_mem_alloc_t alloc;
        bool fellBack = false;
        if (gm_memory_pool_alloc_shared_buffer(&RDNA4P.core, false, GM_STORAGE_SHARED,
                                               (uint64_t)len, 256ull,
                                               forceSharedVram ? true : false,
                                               &alloc, &fellBack) == VK_SUCCESS) {
            _mem.core = alloc;
            _mem.mem = alloc.mem;
            _mem.off = alloc.offset;
            _mem.size = alloc.size;
            _mem.mt = alloc.mem_type;
            _mem.map = alloc.mapped;
            _mem.devLocal = alloc.is_device_local ? YES : NO;
            _ptr = alloc.mapped;
            if (initBytes && _ptr) memcpy(_ptr, initBytes, len);
        }
    }
    return self;
}

- (void)dealloc {
    if (_hasManaged) {
        gm_managed_buf_destroy(&RDNA4R.managedMgr, &_managed, 0ull);
    } else if (_mem.mem != VK_NULL_HANDLE) {
        rdna4_mem_free(&_mem);
    }
    if (_buf != VK_NULL_HANDLE && !_hasManaged && RDNA4R.ok) {
        vkDestroyBuffer(RDNA4R.dev, _buf, NULL);
    }
    gm_memory_pool_account_logical(&RDNA4P.core, -(int64_t)_len);
    atomic_fetch_sub_explicit(&rdna4_alloc_total, (uint64_t)_len, memory_order_acq_rel);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)length { return _len; }
- (NSUInteger)allocatedSize { return _len; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)_sm; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)_cm; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)_hz; }
- (void *)contents { return _hasManaged ? _managed.contents : _ptr; }
- (VkBuffer)vkBuffer { return _hasManaged ? _managed.active_buf : _buf; }
- (BOOL)rdna4HostReadOnly { return _hostReadOnly; }
- (BOOL)rdna4ManagedDual { return _hasManaged && _managed.managed_dual; }

- (uint32_t)rdna4BackingGen {
    return _hasManaged ? atomic_load_explicit(&_managed.backing_gen, memory_order_acquire) : 1u;
}

/* Internal transient GPU VA lookup: NEVER pins bda_pinned. */
- (uint64_t)rdna4InternalGpuAddress {
    return _hasManaged ? (uint64_t)gm_managed_internal_va(&_managed) : (uint64_t)_va;
}

/* External persistent GPU VA capture: pins bda_pinned = true and registers in BDA map. */
- (uint64_t)gpuAddress {
    uint64_t va = _hasManaged
        ? (uint64_t)gm_managed_pin_bda(&RDNA4R.managedMgr, &_managed, GM_BDA_PIN_GPU_ADDRESS)
        : (uint64_t)_va;
    if (va) {
        pthread_mutex_lock(&g_bdaRegMu);
        if (!g_bdaBufs) g_bdaBufs = [NSMapTable strongToWeakObjectsMapTable];
        [g_bdaBufs setObject:self forKey:@(va)];
        pthread_mutex_unlock(&g_bdaRegMu);
    }
    return va;
}

- (void)didModifyRange:(NSRange)r {
    if (_hasManaged) {
        gm_managed_did_modify_range(&RDNA4R.managedMgr, &_managed, (uint64_t)r.location, (uint64_t)r.length);
    }
    rdna4_argument_note_dirty_range(self, r);
}

- (void)rdna4NotePreEncodeWrite:(BOOL)isWrite optimalTex:(BOOL)isOptTex {
    if (!_hasManaged) return;
    gm_managed_on_pre_encode_touch(&RDNA4R.managedMgr, &_managed,
                                   isWrite ? true : false, isOptTex ? true : false,
                                   rdna4_now());
    _buf = _managed.active_buf;
    _va = _managed.active_va;
}

RDNA4_RESOURCE_SPI
@end
