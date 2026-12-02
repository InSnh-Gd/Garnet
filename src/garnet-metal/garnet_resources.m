/*
 * garnet_resources.m - Production RDNA4Buffer ObjC ABI shell over core/gm_memory_pool
 * and core/gm_managed_lifecycle.
 * Implements complete VkBuffer creation, memory binding (Shared/Private/Managed/NoCopy/Heap),
 * BDA resolution, managed dual-copy BDA pinning, BAR0 VRAM opt-in for >64 MiB Shared buffers,
 * and linear buffer-backed texture views.
 */
#include "garnet_metal_internal.h"
#include <string.h>

static NSMutableArray<NSValue *> *g_bufReg = nil;
static pthread_mutex_t g_bufRegMu = PTHREAD_MUTEX_INITIALIZER;

static VkBufferUsageFlags gm_metal_buffer_usage_flags(void) {
    VkBufferUsageFlags u =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (RDNA4R.bufferAddress) u |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (RDNA4R.accelStruct) {
        u |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
             VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR;
    }
    return u;
}

GARNET_INTERNAL VkResult rdna4_mem_alloc(uint32_t memType, VkMemoryRequirements mr,
                                         BOOL hostMap, BOOL dedicated,
                                         VkBuffer dedBuf, VkImage dedImg,
                                         RDNA4Mem *out) {
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    memset(out, 0, sizeof(*out));
    gm_mem_alloc_t a;
    VkResult r;
    if (dedicated || mr.size > GM_POOL_SUBALLOC_MAX_BYTES) {
        r = gm_memory_pool_alloc_dedicated(&RDNA4P.core, mr.size, memType,
                                           hostMap ? true : false,
                                           dedicated ? true : false, dedBuf, dedImg, &a);
    } else {
        r = gm_memory_pool_suballoc(&RDNA4P.core, mr.size, mr.alignment, memType,
                                    hostMap ? true : false, &a);
    }
    if (r != VK_SUCCESS) return r;
    out->mem = a.mem;
    out->off = a.offset;
    out->sz = a.size;
    out->mt = a.mem_type;
    out->isDevLocal = a.is_device_local ? YES : NO;
    out->pooled = a.pooled ? YES : NO;
    out->slabIdx = a.slab_idx;
    out->map = a.mapped;
    atomic_store_explicit(&rdna4_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.alloc_total, memory_order_acquire),
                          memory_order_release);
    atomic_store_explicit(&rdna4_vram_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire),
                          memory_order_release);
    return VK_SUCCESS;
}

GARNET_INTERNAL void rdna4_mem_free(RDNA4Mem *m) {
    if (!m || m->mem == VK_NULL_HANDLE) return;
    gm_mem_alloc_t a;
    memset(&a, 0, sizeof(a));
    a.mem = m->mem;
    a.offset = m->off;
    a.size = m->sz;
    a.mem_type = m->mt;
    a.is_device_local = m->isDevLocal ? true : false;
    a.pooled = m->pooled ? true : false;
    a.slab_idx = m->slabIdx;
    a.mapped = m->map;
    gm_memory_pool_free(&RDNA4P.core, &a);
    memset(m, 0, sizeof(*m));
    atomic_store_explicit(&rdna4_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.alloc_total, memory_order_acquire),
                          memory_order_release);
    atomic_store_explicit(&rdna4_vram_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire),
                          memory_order_release);
}

static void gm_buf_reg_add(RDNA4Buffer *b) {
    pthread_mutex_lock(&g_bufRegMu);
    if (!g_bufReg) g_bufReg = [NSMutableArray array];
    [g_bufReg addObject:[NSValue valueWithNonretainedObject:b]];
    pthread_mutex_unlock(&g_bufRegMu);
}

static void gm_buf_reg_remove(RDNA4Buffer *b) {
    pthread_mutex_lock(&g_bufRegMu);
    for (NSInteger i = (NSInteger)g_bufReg.count - 1; i >= 0; --i) {
        if ([g_bufReg[(NSUInteger)i] nonretainedObjectValue] == b) {
            [g_bufReg removeObjectAtIndex:(NSUInteger)i];
            break;
        }
    }
    pthread_mutex_unlock(&g_bufRegMu);
}

GARNET_INTERNAL RDNA4Buffer *rdna4_mtl4_lookup_buffer(id dev, uint64_t gpuAddr, VkDeviceSize *outOff) {
    (void)dev;
    if (!gpuAddr) return nil;
    RDNA4Buffer *found = nil;
    pthread_mutex_lock(&g_bufRegMu);
    for (NSValue *v in g_bufReg) {
        RDNA4Buffer *b = [v nonretainedObjectValue];
        if (!b || !b->_va) continue;
        if (gpuAddr >= b->_va && gpuAddr < b->_va + b->_len) {
            found = b;
            if (outOff) *outOff = (VkDeviceSize)(gpuAddr - b->_va);
            break;
        }
    }
    pthread_mutex_unlock(&g_bufRegMu);
    return found;
}

GARNET_INTERNAL id rdna4_mtl4_indirect_buffer(id dev, uint64_t gpuAddr, uint64_t reqBytes, VkDeviceSize *outOff) {
    VkDeviceSize off = 0;
    RDNA4Buffer *b = rdna4_mtl4_lookup_buffer(dev, gpuAddr, &off);
    if (!b || (uint64_t)off + reqBytes > b->_len) return nil;
    if (outOff) *outOff = off;
    return b;
}

@implementation RDNA4Buffer

+ (void)load {
    Protocol *protos[] = { @protocol(MTLBuffer), @protocol(MTLResource) };
    rdna4_add_protocols(self, protos, 2u);
}

- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                         bytes:(const void *)bytes noCopy:(BOOL)noCopy readOnly:(BOOL)ro
                          heap:(RDNA4Heap *)heap {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _len = len;
    _sm = (opts >> 4) & 0xfu;
    _cm = opts & 0xfu;
    _hz = (opts >> 8) & 0x3u;
    _hpHeap = heap;
    _resUid = rdna4_resource_uid();
    _hostReadOnly = ro;
    _isImported = noCopy;
    _purgeState = GM_PURGEABLE_NON_VOLATILE;

    const VkDeviceSize vkLen = (VkDeviceSize)(len ? len : 16u);
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_buffer) return self;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    if (!heap && _sm == MTLStorageModeManaged) {
        if (gm_managed_buf_init(&RDNA4R.managedMgr, (uint64_t)vkLen, gm_metal_buffer_usage_flags(),
                                &_managed) != VK_SUCCESS) {
            return nil;
        }
        _hasManaged = YES;
        _buf = _managed.gtt_buf;
        _ptr = _managed.contents;
        _va = _managed.gtt_va;
        if (bytes && len && _ptr) {
            memcpy(_ptr, bytes, len);
            gm_managed_did_modify_range(&RDNA4R.managedMgr, &_managed, 0ull, (uint64_t)len);
        }
        gm_buf_reg_add(self);
        return self;
    }

    VkExternalMemoryBufferCreateInfo extBufCi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    BOOL wantHostImport = (noCopy && bytes != NULL && RDNA4R.coreDev.feats.external_memory_host &&
                           vk->get_mem_host_ptr_props != NULL &&
                           (((uintptr_t)bytes & 4095u) == 0u));

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = wantHostImport ? &extBufCi : NULL,
        .size = vkLen,
        .usage = gm_metal_buffer_usage_flags(),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vk->create_buffer(RDNA4R.dev, &bci, NULL, &_buf) != VK_SUCCESS) {
        return nil;
    }

    VkMemoryRequirements mr;
    BOOL prefersDed = NO, requiresDed = NO;
    rdna4_requirements2(_buf, VK_NULL_HANDLE, &mr, &prefersDed, &requiresDed, NO);

    if (heap) {
        /* Sub-allocate from heap backing memory (Private -> VRAM, Shared -> cached GTT). */
        uint64_t off = 0, aid = 0;
        if (!gm_heap_alloc_take(&heap->_alloc, (uint64_t)mr.size, (uint64_t)(mr.alignment ? mr.alignment : 256u),
                                &off, &aid) ||
            heap->_backing.mem == VK_NULL_HANDLE) {
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            return nil;
        }
        if (vk->bind_buffer_memory(RDNA4R.dev, _buf, heap->_backing.mem, (VkDeviceSize)off) != VK_SUCCESS) {
            gm_heap_alloc_release(&heap->_alloc, aid);
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            return nil;
        }
        _heapOff = (NSUInteger)off;
        _heapAllocId = aid;
        _ptr = heap->_backing.map ? ((uint8_t *)heap->_backing.map + off) : NULL;
        [heap rdna4TrackResource:self];
    } else if (wantHostImport) {
        VkMemoryHostPointerPropertiesEXT hp = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        };
        if (vk->get_mem_host_ptr_props(RDNA4R.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                       bytes, &hp) == VK_SUCCESS) {
            int mt = rdna4_find_mem(mr.memoryTypeBits & hp.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u);
            if (mt >= 0) {
                VkImportMemoryHostPointerInfoEXT imp = {
                    .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                    .pHostPointer = (void *)bytes,
                };
                VkMemoryAllocateFlagsInfo afi = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                    .pNext = &imp,
                    .flags = RDNA4R.bufferAddress ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0u,
                };
                VkMemoryAllocateInfo mai = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                    .pNext = &afi,
                    .allocationSize = (mr.size + 4095u) & ~4095ull,
                    .memoryTypeIndex = (uint32_t)mt,
                };
                if (vk->allocate_memory(RDNA4R.dev, &mai, NULL, &_mem.mem) == VK_SUCCESS &&
                    vk->bind_buffer_memory(RDNA4R.dev, _buf, _mem.mem, 0u) == VK_SUCCESS) {
                    _mem.sz = mai.allocationSize;
                    _mem.mt = (uint32_t)mt;
                    _mem.map = (void *)bytes;
                    _ptr = (void *)bytes;
                } else {
                    if (_mem.mem != VK_NULL_HANDLE) vk->free_memory(RDNA4R.dev, _mem.mem, NULL);
                    _mem.mem = VK_NULL_HANDLE;
                    wantHostImport = NO;
                }
            } else {
                wantHostImport = NO;
            }
        } else {
            wantHostImport = NO;
        }
    }

    if (!heap && !wantHostImport) {
        if (_sm == MTLStorageModePrivate) {
            int mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            if (mt < 0) mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, 0u);
            if (mt < 0 ||
                rdna4_mem_alloc((uint32_t)mt, mr, NO, prefersDed || requiresDed, _buf, VK_NULL_HANDLE, &_mem) != VK_SUCCESS) {
                vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
                _buf = VK_NULL_HANDLE;
                return nil;
            }
        } else {
            /* Shared buffer placement: cached GTT by default; >64 MiB tries BAR0 VRAM first
             * ONLY when GARNET_SHARED_VRAM=1 on Full-BAR, falling back to cached GTT on OOM. */
            gm_mem_alloc_t a;
            VkResult sr = gm_memory_pool_alloc_shared_buffer(&RDNA4P.core, mr.size, mr.alignment,
                                                             mr.memoryTypeBits, false, &a);
            if (sr != VK_SUCCESS) {
                vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
                _buf = VK_NULL_HANDLE;
                return nil;
            }
            _mem.mem = a.mem;
            _mem.off = a.offset;
            _mem.sz = a.size;
            _mem.mt = a.mem_type;
            _mem.isDevLocal = a.is_device_local ? YES : NO;
            _mem.pooled = a.pooled ? YES : NO;
            _mem.slabIdx = a.slab_idx;
            _mem.map = a.mapped;
            _ptr = a.mapped;
            atomic_store_explicit(&rdna4_alloc_total,
                                  atomic_load_explicit(&RDNA4P.core.alloc_total, memory_order_acquire),
                                  memory_order_release);
            atomic_store_explicit(&rdna4_vram_alloc_total,
                                  atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire),
                                  memory_order_release);
        }
        if (vk->bind_buffer_memory(RDNA4R.dev, _buf, _mem.mem, _mem.off) != VK_SUCCESS) {
            rdna4_mem_free(&_mem);
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            return nil;
        }
        if (bytes && len && _ptr) {
            memcpy(_ptr, bytes, len);
        }
    }

    _va = rdna4_vkGetBufferAddress(_buf);
    gm_buf_reg_add(self);
    return self;
}

- (void)dealloc {
    gm_buf_reg_remove(self);
    if (_hasManaged) {
        gm_managed_buf_destroy(&RDNA4R.managedMgr, &_managed);
        _buf = VK_NULL_HANDLE;
        _ptr = NULL;
    } else {
        if (_buf != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_buffer) {
            RDNA4R.coreDev.vk.destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
        }
        if (_hpHeap && _heapAllocId) {
            gm_heap_alloc_release(&_hpHeap->_alloc, _heapAllocId);
        } else if (_mem.mem != VK_NULL_HANDLE) {
            if (_isImported && RDNA4R.ok && RDNA4R.coreDev.vk.free_memory) {
                RDNA4R.coreDev.vk.free_memory(RDNA4R.dev, _mem.mem, NULL);
                memset(&_mem, 0, sizeof(_mem));
            } else {
                rdna4_mem_free(&_mem);
            }
        }
    }
    if (_deallocator && _ptr) {
        _deallocator(_ptr, _len);
        _deallocator = nil;
    }
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)length { return _len; }
- (NSUInteger)allocatedSize { return _mem.sz ? (NSUInteger)_mem.sz : _len; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)_sm; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)_cm; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)_hz; }
- (MTLResourceOptions)resourceOptions { return (_sm << 4) | _cm | (_hz << 8); }
- (id<MTLHeap>)heap { return (id<MTLHeap>)_hpHeap; }
- (NSUInteger)heapOffset { return _heapOff; }
- (void *)contents { return _hasManaged ? _managed.contents : _ptr; }
- (BOOL)rdna4HostReadOnly { return _hostReadOnly; }
- (BOOL)rdna4ManagedDual { return _hasManaged && _managed.managed_dual ? YES : NO; }
- (VkDeviceSize)rdna4VkOffset { return _hpHeap ? (VkDeviceSize)_heapOff : (VkDeviceSize)0u; }

- (VkBuffer)vkBuffer {
    return _hasManaged ? gm_managed_active_vk_buffer(&_managed) : _buf;
}

- (uint32_t)rdna4BackingGen {
    return _hasManaged ? gm_managed_backing_gen(&_managed) : 0u;
}

- (uint64_t)gpuAddress {
    if (_hasManaged) {
        return (uint64_t)gm_managed_pin_bda(&RDNA4R.managedMgr, &_managed, GM_PIN_EXT_GPU_ADDRESS);
    }
    return (uint64_t)_va;
}

- (uint64_t)rdna4InternalGpuAddress {
    return _hasManaged ? (uint64_t)gm_managed_active_va(&_managed) : (uint64_t)_va;
}

- (void)didModifyRange:(NSRange)r {
    rdna4_argument_note_dirty_range(self, r);
    if (_hasManaged) {
        gm_managed_did_modify_range(&RDNA4R.managedMgr, &_managed, (uint64_t)r.location, (uint64_t)r.length);
    }
}

- (void)rdna4NotePreEncodeWrite:(BOOL)isWrite optimalTex:(BOOL)isOptTex {
    if (_hasManaged) {
        gm_managed_note_pre_encode(&RDNA4R.managedMgr, &_managed, isWrite ? true : false, isOptTex ? true : false);
    }
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow {
    if (!desc) return nil;
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithBuffer:self descriptor:desc
                                                        offset:offset bytesPerRow:bytesPerRow];
}

- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}
- (void)makeAliasable { _aliasable = YES; }
- (BOOL)isAliasable { return _aliasable; }

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    MTLPurgeableState prev = (MTLPurgeableState)_purgeState;
    if (state >= MTLPurgeableStateNonVolatile && state <= MTLPurgeableStateEmpty) {
        _purgeState = (NSUInteger)state;
    }
    return prev;
}

RDNA4_RESOURCE_SPI
@end
