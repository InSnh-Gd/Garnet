/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_heap.mm - Hidden-visibility Objective-C++ MTLHeap implementation.
 */
#import "gm_native_objc_heap.h"
#import "gm_native_objc_texture.h"

#include "gm_native_mtl_gfx_state.h"

#include <algorithm>
#include <string>

namespace {

static NSInteger heap_status_code(gm::native::mtl::MtlStatus st) {
    switch (st) {
    case gm::native::mtl::MtlStatus::Unsupported:
        return 1;
    case gm::native::mtl::MtlStatus::InvalidArgument:
    case gm::native::mtl::MtlStatus::OutOfBounds:
    case gm::native::mtl::MtlStatus::Overlap:
        return 5;
    default:
        return 4;
    }
}

static uint64_t storage_mode_from_options(MTLResourceOptions opts, MTLStorageMode fallback) {
    const uint64_t sm = (static_cast<uint64_t>(opts) & 0xF0ull) >> 4;
    if (opts == 0) {
        return static_cast<uint64_t>(fallback);
    }
    return sm;
}

static uint64_t align_up_u64(uint64_t v, uint64_t align) {
    if (align <= 1ull) return v;
    const uint64_t mask = align - 1ull;
    if (v > UINT64_MAX - mask) return v;
    return (v + mask) & ~mask;
}

} // namespace

@implementation GarnetNativeHeap {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
    gm::native::mtl::MtlHeapAllocator _alloc;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLHazardTrackingMode _hazardTrackingMode;
    MTLResourceOptions _resourceOptions;
    MTLHeapType _type;
    NSUInteger _logicalSize;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !descriptor || ![descriptor isKindOfClass:[MTLHeapDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newHeapWithDescriptor requires a valid MTLHeapDescriptor");
        }
        return nil;
    }

    MTLHeapDescriptor *hd = static_cast<MTLHeapDescriptor *>(descriptor);
    gm::native::mtl::HeapDescInput in;
    in.size = static_cast<uint64_t>(hd.size);
    in.storage_mode = static_cast<uint64_t>(hd.storageMode);
    in.cpu_cache_mode = static_cast<uint64_t>(hd.cpuCacheMode);
    in.hazard_tracking_mode = static_cast<uint64_t>(hd.hazardTrackingMode);
    in.resource_options = static_cast<uint64_t>(hd.resourceOptions);
    in.type = static_cast<uint64_t>(hd.type);
    in.max_device_bytes = core->maxWorkingSetBytes;

    gm::native::mtl::ValidatedHeapDesc vhd;
    std::string err;
    const auto vst = gm::native::mtl::validate_heap_desc(in, vhd, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                heap_status_code(vst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    const bool isPrivate = (vhd.storage_mode == gm::native::mtl::MtlStorageMode::Private);
    const bool preferVram = isPrivate || (core->barInfo.bar_class == gm::native::BarClass::FullBar);
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        static constexpr uint64_t kHeapBackingAlign = 65536ull; /* GFX12 SW_64KB_2D placement alignment */
        const bool ok = isPrivate
                            ? core->runner->alloc_private_buffer_aligned(vhd.aligned_size, kHeapBackingAlign, _bo, err)
                            : core->runner->alloc_buffer_aligned(vhd.aligned_size, preferVram, kHeapBackingAlign, _bo, err);
        if (!ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"MTLHeap backing BO alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
    }

    const auto ist = _alloc.init(_bo.size, _bo.gpu_va, vhd.storage_mode, vhd.cpu_cache_mode, vhd.type, err);
    if (ist != gm::native::mtl::MtlStatus::Ok) {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (core->runner) {
            core->runner->free_buffer(_bo);
        }
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                heap_status_code(ist), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _storageMode = static_cast<MTLStorageMode>(vhd.storage_mode);
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(vhd.cpu_cache_mode);
    _hazardTrackingMode = static_cast<MTLHazardTrackingMode>(vhd.hazard_tracking_mode);
    _resourceOptions = hd.resourceOptions;
    _type = static_cast<MTLHeapType>(vhd.type);
    _logicalSize = static_cast<NSUInteger>(_bo.size);
    return self;
}

- (void)dealloc {
    if (_core && _bo.gpu_va != 0ull) {
        std::lock_guard<std::mutex> lock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(_bo);
        }
    }
}

- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return _resourceOptions; }
- (MTLHeapType)type { return _type; }
- (NSUInteger)size { return _logicalSize; }
- (NSUInteger)usedSize { return static_cast<NSUInteger>(_alloc.used_size()); }
- (NSUInteger)currentAllocatedSize { return static_cast<NSUInteger>(_alloc.current_allocated_size()); }

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    return static_cast<NSUInteger>(_alloc.max_available_size_with_alignment(static_cast<uint64_t>(alignment)));
}

- (void)makeAliasable {
    _alloc.make_aliasable();
}

- (BOOL)isAliasable {
    return _alloc.is_aliasable() ? YES : NO;
}

- (void)gmReleaseAllocHandle:(uint64_t)handle {
    _alloc.free(handle);
}

- (void)gmMarkAllocAliasable:(uint64_t)handle {
    (void)_alloc.mark_allocation_aliasable(handle);
}

- (const gm::native::NativeBuffer &)gmBackingBO {
    return _bo;
}

- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [self gmCreateBufferWithLength:length options:options hasOffset:NO offset:0];
}

- (nullable id)newBufferWithLength:(NSUInteger)length
                           options:(MTLResourceOptions)options
                            offset:(NSUInteger)offset {
    return [self gmCreateBufferWithLength:length options:options hasOffset:YES offset:offset];
}

- (nullable id)gmCreateBufferWithLength:(NSUInteger)length
                                options:(MTLResourceOptions)options
                              hasOffset:(BOOL)hasOffset
                                 offset:(NSUInteger)offset {
    GarnetDevice *dev = self.device;
    if (!_core || !dev || length == 0) {
        return nil;
    }
    const uint64_t childSM = storage_mode_from_options(options, _storageMode);
    std::string err;
    if (_alloc.validate_child_storage_mode(childSM, err) != gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }

    uint64_t subSize = 0ull, subAlign = 0ull;
    gm::native::mtl::compute_heap_buffer_size_and_align(static_cast<uint64_t>(length), subSize, subAlign);
    uint64_t subOffset = 0ull;
    uint64_t handle = 0ull;
    gm::native::mtl::MtlStatus st = gm::native::mtl::MtlStatus::Ok;
    if (hasOffset) {
        subOffset = static_cast<uint64_t>(offset);
        st = _alloc.alloc_placement(subOffset, subSize, subAlign, handle, err);
    } else {
        st = _alloc.alloc_automatic(subSize, subAlign, subOffset, handle, err);
    }
    if (st != gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }

    gm::native::NativeBuffer subBO = _bo;
    subBO.gpu_va = _bo.gpu_va + subOffset;
    subBO.size = subSize;
    subBO.cpu = _bo.cpu ? (static_cast<uint8_t *>(_bo.cpu) + subOffset) : nullptr;

    MTLResourceOptions effOpts =
        (static_cast<MTLResourceOptions>(_storageMode) << 4) |
        (options & 0x0Full);
    GarnetNativeBuffer *buf = [[GarnetNativeBuffer alloc] initWithHeap:self
                                                                  core:_core
                                                                device:dev
                                                                    bo:subBO
                                                                offset:static_cast<NSUInteger>(subOffset)
                                                                length:length
                                                               options:effOpts
                                                            heapHandle:handle
                                                                 error:nil];
    if (!buf) {
        _alloc.free(handle);
        return nil;
    }
    return buf;
}

- (nullable id)gmComputeTexAllocSize:(id)descriptor
                             outSize:(uint64_t &)outSize
                            outAlign:(uint64_t &)outAlign {
    outSize = 0ull;
    outAlign = 4096ull;
    if (!descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
        return nil;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    gm::native::mtl::TexDescInput in;
    in.texture_type = static_cast<uint64_t>(td.textureType);
    in.pixel_format = static_cast<uint32_t>(td.pixelFormat);
    in.width = static_cast<uint64_t>(td.width);
    in.height = static_cast<uint64_t>(td.height);
    in.depth = static_cast<uint64_t>(td.depth);
    in.mipmap_levels = static_cast<uint64_t>(td.mipmapLevelCount);
    in.array_length = static_cast<uint64_t>(td.arrayLength);
    in.sample_count = static_cast<uint64_t>(td.sampleCount);
    in.storage_mode = static_cast<uint64_t>(td.storageMode);
    in.cpu_cache = static_cast<uint64_t>(td.cpuCacheMode);
    in.usage = static_cast<uint64_t>(td.usage);

    gm::native::mtl::ValidatedTexDesc vdesc;
    std::string err;
    if (gm::native::mtl::validate_texture_desc(in, _core->maxWorkingSetBytes, vdesc, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }
    const uint32_t rowAlign = vdesc.prefer_linear ? gm::native::mtl::kGfx12LinearRowAlign : 1u;
    gm::native::mtl::LinearTexLayout ll;
    if (gm::native::mtl::compute_linear_texture_layout(vdesc, rowAlign, ll, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }
    uint64_t sz = ll.total_bytes;
    uint64_t align = vdesc.prefer_linear ? 4096ull : 65536ull;
    if (_core->surfaceCtxReady) {
        gm::native::NativeTextureDesc sd;
        sd.texture_type = static_cast<gm::native::TextureType>(static_cast<uint32_t>(vdesc.texture_type));
        sd.pixel_format = static_cast<gm::native::PixelFormat>(vdesc.pixel_format);
        sd.width = vdesc.width;
        sd.height = vdesc.height;
        sd.depth = vdesc.depth;
        sd.mipmap_levels = vdesc.mipmap_levels;
        sd.array_length = vdesc.array_length;
        sd.sample_count = vdesc.sample_count;
        sd.linear = vdesc.prefer_linear;
        sd.allow_dcc = !vdesc.prefer_linear;
        gm::native::NativeSurfaceLayout sl;
        if (_core->surfaceCtx.compute_layout(sd, sl, err) && sl.valid) {
            sz = std::max<uint64_t>(sz, sl.total_size);
            align = std::max<uint64_t>(align, sl.alignment ? sl.alignment : 4096ull);
        }
    }
    outAlign = align;
    outSize = std::max<uint64_t>(align_up_u64(sz, align), align);
    return td;
}

- (nullable id)newTextureWithDescriptor:(id)descriptor {
    return [self gmCreateTextureWithDescriptor:descriptor hasOffset:NO offset:0];
}

- (nullable id)newTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset {
    return [self gmCreateTextureWithDescriptor:descriptor hasOffset:YES offset:offset];
}

- (nullable id)gmCreateTextureWithDescriptor:(id)descriptor
                                   hasOffset:(BOOL)hasOffset
                                      offset:(NSUInteger)offset {
    GarnetDevice *dev = self.device;
    if (!_core || !dev || !descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
        return nil;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    std::string err;
    if (_alloc.validate_child_storage_mode(static_cast<uint64_t>(td.storageMode), err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }

    uint64_t subSize = 0ull, subAlign = 4096ull;
    if (![self gmComputeTexAllocSize:td outSize:subSize outAlign:subAlign]) {
        return nil;
    }
    uint64_t subOffset = 0ull;
    uint64_t handle = 0ull;
    gm::native::mtl::MtlStatus st = gm::native::mtl::MtlStatus::Ok;
    if (hasOffset) {
        subOffset = static_cast<uint64_t>(offset);
        st = _alloc.alloc_placement(subOffset, subSize, subAlign, handle, err);
    } else {
        st = _alloc.alloc_automatic(subSize, subAlign, subOffset, handle, err);
    }
    if (st != gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }

    gm::native::NativeBuffer subBO = _bo;
    subBO.gpu_va = _bo.gpu_va + subOffset;
    subBO.size = subSize;
    subBO.cpu = _bo.cpu ? (static_cast<uint8_t *>(_bo.cpu) + subOffset) : nullptr;

    GarnetNativeTexture *tex =
        [[GarnetNativeTexture alloc] initWithHeap:self
                                             core:_core
                                           device:dev
                                       descriptor:td
                                               bo:subBO
                                           offset:static_cast<NSUInteger>(subOffset)
                                       heapHandle:handle
                                            error:nil];
    if (!tex) {
        _alloc.free(handle);
        return nil;
    }
    return tex;
}

@end
