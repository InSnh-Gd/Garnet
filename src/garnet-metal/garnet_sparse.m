// garnet_sparse.m - GarnetMetal modular compilation unit: Metal 3 sparse textures and resource-state encoder.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#include "garnet_sparse_internal.h"
#include "garnet_fencewait.h"
#include "garnet_buffer_ranges.h"
#include "garnet_sparse.h"

@class RDNA4SparseBackingPool;
@class RDNA4SparsePendingOp;

@interface RDNA4SparseBackingPool : NSObject {
    pthread_mutex_t _mu;
    BOOL _muInit;
    rdna4sp_tile_pool _pool;
    uint64_t _capacityBytes;
    BOOL _ownsAccounting;
}
- (instancetype)initWithCapacityBytes:(uint64_t)capacityBytes ownsAccounting:(BOOL)ownsAcct error:(NSError **)err;
- (BOOL)ensureFreeTiles:(uint64_t)need memoryTypeBits:(uint32_t)mtBits error:(NSError **)err;
- (rdna4sp_tile_pool *)pool;
- (pthread_mutex_t *)mutex;
- (NSUInteger)capacityBytes;
- (NSUInteger)usedBytes;
- (NSUInteger)availableBytes;
@end

@interface RDNA4SparseBackingPool (GarnetInternalMethods)
- (BOOL)ensureFreeTilesLocked:(uint64_t)need memoryTypeBits:(uint32_t)mtBits error:(NSError **)err;
- (BOOL)ensureBackedCountLocked:(uint64_t)minBackedTiles memoryTypeBits:(uint32_t)mtBits error:(NSError **)err;
@end

@interface RDNA4Heap (RDNA4SparseBacking)
- (RDNA4SparseBackingPool *)rdna4SparseBackingPoolWithError:(NSError **)err;
@end

@interface RDNA4SparseHeap () {
    id _dev;
    NSString *_lbl;
    NSUInteger _size;
    NSUInteger _purge;
    unsigned _cc, _hz;
    RDNA4SparseBackingPool *_pool;
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)d error:(NSError **)err;
- (RDNA4SparseBackingPool *)rdna4SparseBackingPool;
+ (void)initialize;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)td;
- (id)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)o;
- (id)newBufferWithLength:(NSUInteger)l options:(MTLResourceOptions)o offset:(NSUInteger)off;
- (id)newBufferWithLength:(NSUInteger)l options:(MTLResourceOptions)o atOffset:(NSUInteger)off;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d atOffset:(NSUInteger)off;
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)al;
- (NSUInteger)setPurgeableState:(NSUInteger)st;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)l;
- (NSUInteger)size;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (NSUInteger)allocatedSize;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (NSUInteger)resourceOptions;
- (NSUInteger)unfilteredResourceOptions;
- (MTLHeapType)type;
- (NSUInteger)protectionOptions;
- (uint64_t)gpuAddress;
- (uint64_t)memoryPoolId;
- (NSString *)formattedDescription:(NSUInteger)indent;
@end

@interface RDNA4SparseTexture () {
    id _spHeap;
    RDNA4SparseBackingPool *_spPool;
    NSMutableSet<RDNA4SparseBackingPool *> *_spExtraPools;
    rdna4sp_texture_state _spState;
    rdna4mtl4_sparse_tex_placement _spPlacement;
    uint32_t _spMemTypeBits;
    pthread_mutex_t _spMu;
    BOOL _spMuInit;
}
- (instancetype)initSparseWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(id)heap error:(NSError **)err;
- (const rdna4sp_texture_state *)rdna4SparseState;
- (BOOL)rdna4ValidateRegions:(const rdna4sp_region *)regions mipLevels:(const uint64_t *)mips
                      slices:(const uint64_t *)slices count:(size_t)count
                        mode:(MTLSparseTextureMappingMode)mode error:(NSError **)err;
- (BOOL)rdna4ExecuteSparseMode:(MTLSparseTextureMappingMode)mode
                       regions:(const rdna4sp_region *)regions
                     mipLevels:(const uint64_t *)mips
                        slices:(const uint64_t *)slices
                         count:(size_t)count
                         error:(NSError **)err;
- (BOOL)isSparse;
- (NSUInteger)firstMipmapInTail;
- (NSUInteger)tailSizeInBytes;
- (NSUInteger)allocatedSize;
- (id)heap;
- (NSUInteger)heapOffset;
- (BOOL)isAliasable;
- (void)makeAliasable;
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)lvl slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi;
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)lvl slice:(NSUInteger)slice;
@end

@interface RDNA4SparsePendingOp : NSObject {
@public
    RDNA4SparseTexture *tex;
    MTLSparseTextureMappingMode mode;
    BOOL indirect;
    RDNA4Buffer *indirectBuf;
    NSUInteger indirectOffset;
    rdna4sp_region *regions;
    uint64_t *mips;
    uint64_t *slices;
    size_t count;
}
@end

@interface RDNA4ResourceStateEncoder () {
    RDNA4CommandBuffer *_cb;
    BOOL _ended;
    NSString *_lbl;
    NSMutableArray<RDNA4SparsePendingOp *> *_pendingOps;
}
- (instancetype)initWithCommandBuffer:(id)cb descriptor:(id)desc;
- (void)updateTextureMappings:(id<MTLTexture>)texture
                         mode:(MTLSparseTextureMappingMode)mode
                      regions:(const MTLRegion *)regions
                    mipLevels:(const NSUInteger *)mipLevels
                       slices:(const NSUInteger *)slices
                   numRegions:(NSUInteger)numRegions;
- (void)updateTextureMapping:(id<MTLTexture>)texture
                        mode:(MTLSparseTextureMappingMode)mode
                      region:(MTLRegion)region
                    mipLevel:(NSUInteger)mipLevel
                       slice:(NSUInteger)slice;
- (void)updateTextureMapping:(id<MTLTexture>)texture
                        mode:(MTLSparseTextureMappingMode)mode
              indirectBuffer:(id<MTLBuffer>)indirectBuffer
        indirectBufferOffset:(NSUInteger)indirectBufferOffset;
- (void)updateFence:(id<MTLFence>)fence;
- (void)waitForFence:(id<MTLFence>)fence;
+ (void)initialize;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)l;
- (NSUInteger)getType;
- (void)insertDebugSignpost:(NSString *)s;
- (void)pushDebugGroup:(NSString *)s;
- (void)popDebugGroup;
- (void)rdna4FlushPendingOps;
- (void)endEncoding;
@end

// ---------------------------------------------------------------------------------------------------------------
// Metal Sparse Textures & MTLResourceStateCommandEncoder over Vulkan vkQueueBindSparse / GFX12 PRT.
//
// CRITICAL: NEVER enable MTLGPUFamilyApple6 (1006). Sparse textures work on Mac2/Metal3 via explicit
// sparseTileSize* queries, sparse heaps, and MTLResourceStateCommandEncoder gated strictly on
// rdna4dc_metal3_sparse_texture_ok() (which itself requires kernel ABI 1.13 RDNA4N_CAP_VM_PRT + RADV 0028).
//
// Sparse texture integration notes:
//   1. GarnetDevice.m:
//      a) Place `#include "rdna4_sparse_impl.m"` after `#include "rdna4_gl_drawable_impl.m"`
//         (after RDNA4Buffer, RDNA4Texture, RDNA4Heap, RDNA4Fence, RDNA4CommandBuffer, rdna4_oneshot,
//         and rdna4fw_wait_bounded are defined).
//      b) Register MTLResourceStateCommandEncoder (and optional census entry) in +[GarnetDevice load]:
//           { const char *n[] = { "MTLResourceStateCommandEncoder", "MTLCommandEncoder" };
//             rdna4_add_protocols([RDNA4ResourceStateEncoder class], n, 2, "RDNA4ResourceStateEncoder"); }
//      c) Wire MTLDevice sparse selectors in @implementation GarnetDevice (keep supportsFamily:Apple6 == NO!):
//           - (NSUInteger)sparseTileSizeInBytes { return rdna4_device_sparse_tile_size_in_bytes(); }
//           - (NSUInteger)sparseTileSizeInBytesForSparsePageSize:(NSInteger)sparsePageSize {
//               return rdna4_device_sparse_tile_size_for_page_size(sparsePageSize);
//           }
//           - (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
//                                        pixelFormat:(MTLPixelFormat)pixelFormat
//                                        sampleCount:(NSUInteger)sampleCount {
//               return rdna4_device_sparse_tile_size(textureType, pixelFormat, sampleCount);
//           }
//           - (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
//                                        pixelFormat:(MTLPixelFormat)pixelFormat
//                                        sampleCount:(NSUInteger)sampleCount
//                                     sparsePageSize:(NSInteger)sparsePageSize {
//               return rdna4_device_sparse_tile_size_with_page_size(textureType, pixelFormat, sampleCount, sparsePageSize);
//           }
//           - (void)convertSparsePixelRegions:(const MTLRegion *)pixelRegions
//                               toTileRegions:(MTLRegion *)tileRegions
//                                withTileSize:(MTLSize)tileSize
//                               alignmentMode:(MTLSparseTextureRegionAlignmentMode)mode
//                                  numRegions:(NSUInteger)numRegions {
//               rdna4_device_convert_sparse_pixel_regions(pixelRegions, tileRegions, tileSize, mode, numRegions);
//           }
//           - (void)convertSparseTileRegions:(const MTLRegion *)tileRegions
//                             toPixelRegions:(MTLRegion *)pixelRegions
//                               withTileSize:(MTLSize)tileSize
//                                 numRegions:(NSUInteger)numRegions {
//               rdna4_device_convert_sparse_tile_regions(tileRegions, pixelRegions, tileSize, numRegions);
//           }
//      d) Route MTLHeapTypeSparse (2) in -[GarnetDevice newHeapWithDescriptor:]:
//           if ((NSInteger)d.type == RDNA4SP_HEAP_SPARSE) return rdna4_sparse_heap_new(self, d, NULL);
//   2. RDNA4CommandBuffer (Encoders) / rdna4_command_buffer_impl.inc:
//      Add resource state encoder factories:
//           - (id)resourceStateCommandEncoder { return rdna4_cb_new_resource_state_encoder(self, nil); }
//           - (id)resourceStateCommandEncoderWithDescriptor:(id)d {
//               return rdna4_cb_new_resource_state_encoder(self, d);
//           }
//      Note: RDNA4ResourceStateEncoder uses rdna4EncodeOrderedHostAction: + binary VkSemaphore handoff
//      between vkQueueBindSparse and vkQueueSubmit, so no scheduler rewrite is required. Optional future
//      optimization: attach waitSemaphores directly onto RDNA4CommandSegment for zero-bubble pipelining.
//   3. rdna4_texture_impl.inc & rdna4_heap_impl.inc:
//      RDNA4SparseTexture subclasses RDNA4Texture (isSparse == YES, firstMipmapInTail, tailSizeInBytes),
//      so all existing render/compute/blit encoders accept it via isKindOfClass:[RDNA4Texture class].
//      RDNA4Heap (RDNA4SparseBacking) attaches a lazy 64 KiB backing pool for Private Automatic/Placement
//      heaps; RDNA4SparseHeap natively backs MTLHeapTypeSparse and is accepted by residency sets.
// ---------------------------------------------------------------------------------------------------------------
#ifndef RDNA4_SPARSE_IMPL_INC
#define RDNA4_SPARSE_IMPL_INC


// Lock pure-C constants and wire structs to the real Metal and Vulkan headers.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
_Static_assert((int)MTLSparseTextureMappingModeMap == RDNA4SP_MODE_MAP &&
               (int)MTLSparseTextureMappingModeUnmap == RDNA4SP_MODE_UNMAP,
               "MTLSparseTextureMappingMode values");
_Static_assert((int)MTLSparseTextureRegionAlignmentModeOutward == RDNA4SP_ALIGN_OUTWARD &&
               (int)MTLSparseTextureRegionAlignmentModeInward == RDNA4SP_ALIGN_INWARD,
               "MTLSparseTextureRegionAlignmentMode values");
_Static_assert((int)MTLHeapTypeAutomatic == RDNA4SP_HEAP_AUTOMATIC &&
               (int)MTLHeapTypePlacement == RDNA4SP_HEAP_PLACEMENT,
               "MTLHeapType automatic/placement values");
#if defined(__MAC_11_0)
_Static_assert((int)MTLHeapTypeSparse == RDNA4SP_HEAP_SPARSE, "MTLHeapTypeSparse value");
_Static_assert(sizeof(MTLMapIndirectArguments) == sizeof(rdna4sp_map_indirect_args) &&
               offsetof(MTLMapIndirectArguments, regionOriginX) == offsetof(rdna4sp_map_indirect_args, region_origin_x) &&
               offsetof(MTLMapIndirectArguments, regionOriginY) == offsetof(rdna4sp_map_indirect_args, region_origin_y) &&
               offsetof(MTLMapIndirectArguments, regionOriginZ) == offsetof(rdna4sp_map_indirect_args, region_origin_z) &&
               offsetof(MTLMapIndirectArguments, regionSizeWidth) == offsetof(rdna4sp_map_indirect_args, region_size_width) &&
               offsetof(MTLMapIndirectArguments, regionSizeHeight) == offsetof(rdna4sp_map_indirect_args, region_size_height) &&
               offsetof(MTLMapIndirectArguments, regionSizeDepth) == offsetof(rdna4sp_map_indirect_args, region_size_depth) &&
               offsetof(MTLMapIndirectArguments, mipMapLevel) == offsetof(rdna4sp_map_indirect_args, mip_map_level) &&
               offsetof(MTLMapIndirectArguments, sliceId) == offsetof(rdna4sp_map_indirect_args, slice_id),
               "MTLMapIndirectArguments layout");
#endif
#if defined(__MAC_13_0)
_Static_assert((int)MTLSparsePageSize16 == RDNA4SP_PAGE_SIZE_16 &&
               (int)MTLSparsePageSize64 == RDNA4SP_PAGE_SIZE_64 &&
               (int)MTLSparsePageSize256 == RDNA4SP_PAGE_SIZE_256,
               "MTLSparsePageSize values");
#endif
#pragma clang diagnostic pop
_Static_assert((unsigned)VK_IMAGE_ASPECT_COLOR_BIT == RDNA4SP_ASP_COLOR &&
               (unsigned)VK_IMAGE_ASPECT_DEPTH_BIT == RDNA4SP_ASP_DEPTH &&
               (unsigned)VK_IMAGE_ASPECT_STENCIL_BIT == RDNA4SP_ASP_STENCIL,
               "VkImageAspectFlagBits sparse values");
_Static_assert((unsigned)MTLPixelFormatA8Unorm == RDNA4SP_PF_A8Unorm &&
               (unsigned)MTLPixelFormatR8Unorm == RDNA4SP_PF_R8Unorm &&
               (unsigned)MTLPixelFormatR8Snorm == RDNA4SP_PF_R8Snorm &&
               (unsigned)MTLPixelFormatR8Uint == RDNA4SP_PF_R8Uint &&
               (unsigned)MTLPixelFormatR8Sint == RDNA4SP_PF_R8Sint &&
               (unsigned)MTLPixelFormatR16Unorm == RDNA4SP_PF_R16Unorm &&
               (unsigned)MTLPixelFormatR16Snorm == RDNA4SP_PF_R16Snorm &&
               (unsigned)MTLPixelFormatR16Uint == RDNA4SP_PF_R16Uint &&
               (unsigned)MTLPixelFormatR16Sint == RDNA4SP_PF_R16Sint &&
               (unsigned)MTLPixelFormatR16Float == RDNA4SP_PF_R16Float &&
               (unsigned)MTLPixelFormatRG8Unorm == RDNA4SP_PF_RG8Unorm &&
               (unsigned)MTLPixelFormatRG8Snorm == RDNA4SP_PF_RG8Snorm &&
               (unsigned)MTLPixelFormatRG8Uint == RDNA4SP_PF_RG8Uint &&
               (unsigned)MTLPixelFormatRG8Sint == RDNA4SP_PF_RG8Sint &&
               (unsigned)MTLPixelFormatR32Uint == RDNA4SP_PF_R32Uint &&
               (unsigned)MTLPixelFormatR32Sint == RDNA4SP_PF_R32Sint &&
               (unsigned)MTLPixelFormatR32Float == RDNA4SP_PF_R32Float &&
               (unsigned)MTLPixelFormatRG16Unorm == RDNA4SP_PF_RG16Unorm &&
               (unsigned)MTLPixelFormatRG16Snorm == RDNA4SP_PF_RG16Snorm &&
               (unsigned)MTLPixelFormatRG16Uint == RDNA4SP_PF_RG16Uint &&
               (unsigned)MTLPixelFormatRG16Sint == RDNA4SP_PF_RG16Sint &&
               (unsigned)MTLPixelFormatRG16Float == RDNA4SP_PF_RG16Float &&
               (unsigned)MTLPixelFormatRGBA8Unorm == RDNA4SP_PF_RGBA8Unorm &&
               (unsigned)MTLPixelFormatRGBA8Unorm_sRGB == RDNA4SP_PF_RGBA8Unorm_sRGB &&
               (unsigned)MTLPixelFormatRGBA8Snorm == RDNA4SP_PF_RGBA8Snorm &&
               (unsigned)MTLPixelFormatRGBA8Uint == RDNA4SP_PF_RGBA8Uint &&
               (unsigned)MTLPixelFormatRGBA8Sint == RDNA4SP_PF_RGBA8Sint &&
               (unsigned)MTLPixelFormatBGRA8Unorm == RDNA4SP_PF_BGRA8Unorm &&
               (unsigned)MTLPixelFormatBGRA8Unorm_sRGB == RDNA4SP_PF_BGRA8Unorm_sRGB &&
               (unsigned)MTLPixelFormatRGB10A2Unorm == RDNA4SP_PF_RGB10A2Unorm &&
               (unsigned)MTLPixelFormatRGB10A2Uint == RDNA4SP_PF_RGB10A2Uint &&
               (unsigned)MTLPixelFormatRG11B10Float == RDNA4SP_PF_RG11B10Float &&
               (unsigned)MTLPixelFormatRGB9E5Float == RDNA4SP_PF_RGB9E5Float &&
               (unsigned)MTLPixelFormatBGR10A2Unorm == RDNA4SP_PF_BGR10A2Unorm &&
               (unsigned)MTLPixelFormatRG32Uint == RDNA4SP_PF_RG32Uint &&
               (unsigned)MTLPixelFormatRG32Sint == RDNA4SP_PF_RG32Sint &&
               (unsigned)MTLPixelFormatRG32Float == RDNA4SP_PF_RG32Float &&
               (unsigned)MTLPixelFormatRGBA16Unorm == RDNA4SP_PF_RGBA16Unorm &&
               (unsigned)MTLPixelFormatRGBA16Snorm == RDNA4SP_PF_RGBA16Snorm &&
               (unsigned)MTLPixelFormatRGBA16Uint == RDNA4SP_PF_RGBA16Uint &&
               (unsigned)MTLPixelFormatRGBA16Sint == RDNA4SP_PF_RGBA16Sint &&
               (unsigned)MTLPixelFormatRGBA16Float == RDNA4SP_PF_RGBA16Float &&
               (unsigned)MTLPixelFormatRGBA32Uint == RDNA4SP_PF_RGBA32Uint &&
               (unsigned)MTLPixelFormatRGBA32Sint == RDNA4SP_PF_RGBA32Sint &&
               (unsigned)MTLPixelFormatRGBA32Float == RDNA4SP_PF_RGBA32Float &&
               (unsigned)MTLPixelFormatBC1_RGBA == RDNA4SP_PF_BC1_RGBA &&
               (unsigned)MTLPixelFormatBC1_RGBA_sRGB == RDNA4SP_PF_BC1_RGBA_sRGB &&
               (unsigned)MTLPixelFormatBC2_RGBA == RDNA4SP_PF_BC2_RGBA &&
               (unsigned)MTLPixelFormatBC2_RGBA_sRGB == RDNA4SP_PF_BC2_RGBA_sRGB &&
               (unsigned)MTLPixelFormatBC3_RGBA == RDNA4SP_PF_BC3_RGBA &&
               (unsigned)MTLPixelFormatBC3_RGBA_sRGB == RDNA4SP_PF_BC3_RGBA_sRGB &&
               (unsigned)MTLPixelFormatBC4_RUnorm == RDNA4SP_PF_BC4_RUnorm &&
               (unsigned)MTLPixelFormatBC4_RSnorm == RDNA4SP_PF_BC4_RSnorm &&
               (unsigned)MTLPixelFormatBC5_RGUnorm == RDNA4SP_PF_BC5_RGUnorm &&
               (unsigned)MTLPixelFormatBC5_RGSnorm == RDNA4SP_PF_BC5_RGSnorm &&
               (unsigned)MTLPixelFormatBC6H_RGBFloat == RDNA4SP_PF_BC6H_RGBFloat &&
               (unsigned)MTLPixelFormatBC6H_RGBUfloat == RDNA4SP_PF_BC6H_RGBUfloat &&
               (unsigned)MTLPixelFormatBC7_RGBAUnorm == RDNA4SP_PF_BC7_RGBAUnorm &&
               (unsigned)MTLPixelFormatBC7_RGBAUnorm_sRGB == RDNA4SP_PF_BC7_RGBAUnorm_sRGB &&
               (unsigned)MTLPixelFormatDepth16Unorm == RDNA4SP_PF_Depth16Unorm &&
               (unsigned)MTLPixelFormatDepth32Float == RDNA4SP_PF_Depth32Float &&
               (unsigned)MTLPixelFormatStencil8 == RDNA4SP_PF_Stencil8,
               "MTLPixelFormat sparse table values");

// Lazy Vulkan sparse entry point resolution (mirrors rdna4_counters_impl.inc).
typedef struct {
    PFN_vkQueueBindSparse queueBindSparse;
    PFN_vkGetImageSparseMemoryRequirements getImageSparseMemReqs;
    PFN_vkGetPhysicalDeviceSparseImageFormatProperties getPhysSparseImageFormatProps;
} rdna4_sparse_vk_fn_t;

static const rdna4_sparse_vk_fn_t *rdna4_sparse_vk_fns(void) {
    if (!RDNA4R.ok || !RDNA4R.dev) return NULL;
    static rdna4_sparse_vk_fn_t fns;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (vkGetDeviceProcAddr) {
            fns.queueBindSparse = (PFN_vkQueueBindSparse)vkGetDeviceProcAddr(RDNA4R.dev, "vkQueueBindSparse");
            fns.getImageSparseMemReqs = (PFN_vkGetImageSparseMemoryRequirements)vkGetDeviceProcAddr(RDNA4R.dev, "vkGetImageSparseMemoryRequirements");
        }
        if (rdna4_gipa && RDNA4R.inst) {
            if (!fns.queueBindSparse)
                fns.queueBindSparse = (PFN_vkQueueBindSparse)rdna4_gipa(RDNA4R.inst, "vkQueueBindSparse");
            if (!fns.getImageSparseMemReqs)
                fns.getImageSparseMemReqs = (PFN_vkGetImageSparseMemoryRequirements)rdna4_gipa(RDNA4R.inst, "vkGetImageSparseMemoryRequirements");
            fns.getPhysSparseImageFormatProps = (PFN_vkGetPhysicalDeviceSparseImageFormatProperties)
                rdna4_gipa(RDNA4R.inst, "vkGetPhysicalDeviceSparseImageFormatProperties");
        }
    });
    return &fns;
}

// Execute vkQueueBindSparse on RDNA4R.q with direct VkFence completion + bounded wait.
// Never holds RDNA4R.qlock while waiting. Sets *unresolvedOut = YES on timeout/device-lost without destroying in-flight handles.
static BOOL rdna4_sparse_submit_bind(const VkBindSparseInfo *baseInfo, NSError **err, BOOL *unresolvedOut) {
    if (unresolvedOut) *unresolvedOut = NO;
    if (!baseInfo) { if (err) *err = rdna4_err(140, @"NULL VkBindSparseInfo"); return NO; }
    if (!RDNA4R.ok || !RDNA4R.dev || !RDNA4R.q) {
        if (err) *err = rdna4_err(140, @"RADV device is not open for sparse bind");
        return NO;
    }
    const rdna4_sparse_vk_fn_t *vk = rdna4_sparse_vk_fns();
    if (!vk || !vk->queueBindSparse || !vkCreateFence || !vkDestroyFence || !vkWaitForFences) {
        if (err) *err = rdna4_err(140, @"Vulkan sparse bind or fence entry points unavailable");
        return NO;
    }
    if (atomic_load(&rdna4_submit_fault) != VK_SUCCESS) {
        if (err) *err = rdna4_err(53, @"earlier GPU submission is unresolved; sparse bind disabled");
        return NO;
    }

    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    VkResult vr = vkCreateFence(RDNA4R.dev, &fci, NULL, &fence);
    if (vr != VK_SUCCESS || fence == VK_NULL_HANDLE) {
        if (err) *err = rdna4_err(141, [NSString stringWithFormat:@"vkCreateFence(sparse) = %d", vr]);
        return NO;
    }

    VkBindSparseInfo bi = *baseInfo;
    bi.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO;
    bi.waitSemaphoreCount = 0u;
    bi.pWaitSemaphores = NULL;
    bi.signalSemaphoreCount = 0u;
    bi.pSignalSemaphores = NULL;

    BOOL bindSubmitted = NO, deviceLost = NO;
    rdna4_qlock();
    vr = (VkResult)atomic_load(&rdna4_submit_fault);
    if (vr == VK_SUCCESS) {
        vr = vk->queueBindSparse(RDNA4R.q, 1u, &bi, fence);
        if (vr == VK_SUCCESS) {
            bindSubmitted = YES;
        } else if (vr == VK_ERROR_DEVICE_LOST) {
            deviceLost = YES;
            atomic_store(&rdna4_submit_fault, (int)vr);
        }
    }
    pthread_mutex_unlock(&RDNA4R.qlock);

    if (!bindSubmitted) {
        if (deviceLost) {
            // Unresolved GPU state on VK_ERROR_DEVICE_LOST: do not destroy fence or release backing memory.
            if (unresolvedOut) *unresolvedOut = YES;
            if (err) *err = rdna4_err(142, [NSString stringWithFormat:@"vkQueueBindSparse = %d", vr]);
        } else {
            vkDestroyFence(RDNA4R.dev, fence, NULL);
            if (err) *err = rdna4_err(142, [NSString stringWithFormat:@"vkQueueBindSparse = %d", vr]);
        }
        return NO;
    }

    rdna4_fence_wait_ctx waitCtx = { .fence = fence, .cbid = 0u, .t1 = rdna4_now() };
    int slices = 0;
    vr = (VkResult)rdna4fw_wait_bounded(rdna4_fence_wait_slice, &waitCtx, 0,
                                        RDNA4FW_MAX_SLICES, RDNA4FW_SLICE_NS,
                                        rdna4_fence_wait_pending, &slices);
    if (vr != VK_SUCCESS) {
        atomic_store(&rdna4_submit_fault, (int)vr);
        if (unresolvedOut) *unresolvedOut = YES;
        if (err) *err = rdna4_err(54, [NSString stringWithFormat:@"sparse bind fence wait = %d (%d slice(s))", vr, slices]);
        return NO;
    }

    vkDestroyFence(RDNA4R.dev, fence, NULL);
    return YES;
}

// ---------------------------------------------------------------------------------------------------------------
// RDNA4SparseBackingPool: manages 64 KiB physical tile chunks (<= 64 MiB non-composite VkDeviceMemory blocks)
// shared by both MTLHeapTypeSparse (RDNA4SparseHeap) and Private MTLHeapTypeAutomatic/Placement heaps.
// ---------------------------------------------------------------------------------------------------------------

@implementation RDNA4SparseBackingPool
- (instancetype)initWithCapacityBytes:(uint64_t)capacityBytes ownsAccounting:(BOOL)ownsAcct error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    if (!rdna4sp_pool_init(&_pool, capacityBytes)) {
        if (err) *err = rdna4_err(143, [NSString stringWithFormat:@"invalid sparse tile pool capacity %llu", (unsigned long long)capacityBytes]);
        return nil;
    }
    pthread_mutex_init(&_mu, NULL);
    _muInit = YES;
    _capacityBytes = capacityBytes;
    _ownsAccounting = ownsAcct;
    return self;
}

- (void)dealloc {
    if (_muInit) pthread_mutex_lock(&_mu);
    if (RDNA4R.ok && RDNA4R.dev && vkFreeMemory) {
        for (size_t i = 0; i < _pool.n_chunks; i++) {
            VkDeviceMemory mem = (VkDeviceMemory)(uintptr_t)_pool.chunks[i].mem_handle;
            if (mem != VK_NULL_HANDLE) vkFreeMemory(RDNA4R.dev, mem, NULL);
        }
    }
    rdna4sp_pool_destroy(&_pool);
    if (_ownsAccounting && _capacityBytes) {
        atomic_fetch_sub(&rdna4_heap_reserved, _capacityBytes);
        atomic_fetch_sub(&rdna4_alloc_total, _capacityBytes);
    }
    if (_muInit) {
        pthread_mutex_unlock(&_mu);
        pthread_mutex_destroy(&_mu);
    }
}

- (rdna4sp_tile_pool *)pool { return &_pool; }
- (pthread_mutex_t *)mutex { return &_mu; }

- (NSUInteger)capacityBytes { return (NSUInteger)_capacityBytes; }
- (NSUInteger)usedBytes {
    pthread_mutex_lock(&_mu);
    uint64_t u = (uint64_t)_pool.used_tiles * RDNA4SP_TILE_BYTES;
    pthread_mutex_unlock(&_mu);
    return (NSUInteger)u;
}
- (NSUInteger)availableBytes {
    pthread_mutex_lock(&_mu);
    uint64_t a = (uint64_t)rdna4sp_pool_total_available(&_pool) * RDNA4SP_TILE_BYTES;
    pthread_mutex_unlock(&_mu);
    return (NSUInteger)a;
}

// Caller MUST hold _mu. Lazily allocates <= 64 MiB single non-composite DEVICE_LOCAL chunks up to capacity.
- (BOOL)ensureFreeTilesLocked:(uint64_t)need memoryTypeBits:(uint32_t)mtBits error:(NSError **)err {
    if (rdna4sp_pool_free_backed(&_pool) >= need) return YES;
    if (rdna4sp_pool_total_available(&_pool) < need) {
        if (err) *err = rdna4_err(144, [NSString stringWithFormat:@"sparse heap out of tiles (need %llu, available %u)",
                                        (unsigned long long)need, rdna4sp_pool_total_available(&_pool)]);
        return NO;
    }
    if (!RDNA4R.ok || !RDNA4R.dev || !vkAllocateMemory || !vkFreeMemory) {
        if (err) *err = rdna4_err(144, @"RADV unavailable for sparse tile backing allocation");
        return NO;
    }
    const int mt = rdna4_find_mem(mtBits ? mtBits : UINT32_MAX, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) {
        if (err) *err = rdna4_err(144, @"no device-local memory type for sparse tile backing");
        return NO;
    }
    while (rdna4sp_pool_free_backed(&_pool) < need) {
        const uint32_t unbacked = rdna4sp_pool_unbacked(&_pool);
        if (!unbacked) {
            if (err) *err = rdna4_err(144, @"sparse heap backing capacity exhausted");
            return NO;
        }
        uint64_t missing = need - rdna4sp_pool_free_backed(&_pool);
        // Grow in >= 4 MiB (64-tile) steps when remaining capacity allows, capped at 64 MiB per BO chunk.
        uint64_t chunkTiles = missing < 64u ? 64u : missing;
        if (chunkTiles > unbacked) chunkTiles = unbacked;
        const uint64_t maxChunkTiles = RDNA4SP_MAX_CHUNK_BYTES / RDNA4SP_TILE_BYTES;
        if (chunkTiles > maxChunkTiles) chunkTiles = maxChunkTiles;
        const uint64_t chunkBytes = chunkTiles * RDNA4SP_TILE_BYTES;
        VkMemoryAllocateInfo ma = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = chunkBytes,
            .memoryTypeIndex = (uint32_t)mt,
        };
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkResult vr = vkAllocateMemory(RDNA4R.dev, &ma, NULL, &mem);
        if (vr != VK_SUCCESS || mem == VK_NULL_HANDLE) {
            if (err) *err = rdna4_err(144, [NSString stringWithFormat:@"vkAllocateMemory(sparse chunk %llu B) = %d",
                                            (unsigned long long)chunkBytes, vr]);
            return NO;
        }
        if (!rdna4sp_pool_add_chunk(&_pool, (uint64_t)(uintptr_t)mem, chunkBytes)) {
            vkFreeMemory(RDNA4R.dev, mem, NULL);
            if (err) *err = rdna4_err(144, @"sparse tile pool rejected new chunk");
            return NO;
        }
    }
    return YES;
}

- (BOOL)ensureFreeTiles:(uint64_t)need memoryTypeBits:(uint32_t)mtBits error:(NSError **)err {
    pthread_mutex_lock(&_mu);
    BOOL ok = [self ensureFreeTilesLocked:need memoryTypeBits:mtBits error:err];
    pthread_mutex_unlock(&_mu);
    return ok;
}

// Caller MUST hold _mu. Ensures physical chunks cover [0, minBackedTiles) for explicit placement heapOffset binds.
- (BOOL)ensureBackedCountLocked:(uint64_t)minBackedTiles memoryTypeBits:(uint32_t)mtBits error:(NSError **)err {
    if (minBackedTiles <= _pool.backed_tiles) return YES;
    if (minBackedTiles > _pool.capacity_tiles) {
        if (err) *err = rdna4_err(144, [NSString stringWithFormat:@"placement sparse heap offset exceeds capacity (%llu > %u tiles)",
                                        (unsigned long long)minBackedTiles, _pool.capacity_tiles]);
        return NO;
    }
    const uint64_t needMore = minBackedTiles - _pool.backed_tiles;
    return [self ensureFreeTilesLocked:(uint64_t)rdna4sp_pool_free_backed(&_pool) + needMore
                        memoryTypeBits:mtBits error:err];
}
@end

@class RDNA4SparseTexture;
static RDNA4SparseBackingPool *rdna4_heap_sparse_pool(id heap, NSError **err);
static RDNA4SparseTexture *rdna4_sparse_texture_new(id dev, MTLTextureDescriptor *d, id heap, NSError **err);

// ---------------------------------------------------------------------------------------------------------------
// RDNA4SparseHeap: MTLHeap implementation for MTLHeapTypeSparse (64 KiB GFX12 PRT tile pool, Private only).
// ---------------------------------------------------------------------------------------------------------------

@implementation RDNA4SparseHeap
+ (void)initialize {
    if (self == [RDNA4SparseHeap class]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            const char *n[] = { "MTLHeap" };
            rdna4_add_protocols(self, n, 1, "RDNA4SparseHeap");
        });
    }
}
RDNA4_DNR(RDNA4SparseHeap)

- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)d error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    if (!dev || !d) {
        if (err) *err = rdna4_err(145, @"sparse heap requires a valid device and descriptor");
        return nil;
    }
    if ((NSInteger)d.type != RDNA4SP_HEAP_SPARSE) {
        if (err) *err = rdna4_err(145, @"RDNA4SparseHeap requires MTLHeapTypeSparse");
        return nil;
    }
    if (d.storageMode != MTLStorageModePrivate) {
        if (err) *err = rdna4_err(145, @"sparse heaps require MTLStorageModePrivate");
        return nil;
    }
    if (!d.size) {
        if (err) *err = rdna4_err(145, @"sparse heap size must be non-zero");
        return nil;
    }
    if ((unsigned)d.hazardTrackingMode > 2u) {
        if (err) *err = rdna4_err(145, @"invalid hazardTrackingMode on sparse heap");
        return nil;
    }
    SEL spSel = sel_registerName("sparsePageSize");
    if ([d respondsToSelector:spSel]) {
        NSInteger psize = ((NSInteger (*)(id, SEL))objc_msgSend)(d, spSel);
        if (psize != RDNA4SP_PAGE_SIZE_DEFAULT && psize != RDNA4SP_PAGE_SIZE_16 &&
            psize != RDNA4SP_PAGE_SIZE_64) {
            if (err) *err = rdna4_err(145, [NSString stringWithFormat:@"unsupported MTLSparsePageSize %ld (GFX12 PRT uses 64 KiB tiles)", (long)psize]);
            return nil;
        }
        if (psize == RDNA4SP_PAGE_SIZE_16)
            RDNA4_ONCE("sparse heap: MTLSparsePageSize16 default descriptor mapped to GFX12 64 KiB physical tiles");
    }
    if (!rdna4_radv_open(err)) return nil;
    const rdna4dc_metal3_caps m3 = rdna4_metal3_caps();
    if (!rdna4dc_metal3_sparse_texture_ok(&m3)) {
        if (err) *err = rdna4_err(145, @"sparse textures are unavailable on this RADV/kernel configuration");
        return nil;
    }
    uint64_t req = (uint64_t)d.size;
    if (req > UINT64_MAX - (RDNA4SP_TILE_BYTES - 1u)) {
        if (err) *err = rdna4_err(145, @"sparse heap size overflow");
        return nil;
    }
    uint64_t aligned = (req + RDNA4SP_TILE_BYTES - 1u) & ~(RDNA4SP_TILE_BYTES - 1u);
    rdna4dc_caps caps = [(GarnetDevice *)dev rdna4MemoryCaps];
    if (aligned > caps.allocation_budget || !rdna4_heap_reserve_capacity(aligned, caps.allocation_budget)) {
        if (err) *err = rdna4_err(145, [NSString stringWithFormat:@"sparse heap size %llu exceeds VRAM budget %llu",
                                        (unsigned long long)aligned, (unsigned long long)caps.allocation_budget]);
        return nil;
    }
    atomic_fetch_add(&rdna4_alloc_total, aligned);
    RDNA4SparseBackingPool *pool = [[RDNA4SparseBackingPool alloc] initWithCapacityBytes:aligned ownsAccounting:YES error:err];
    if (!pool) {
        atomic_fetch_sub(&rdna4_heap_reserved, aligned);
        atomic_fetch_sub(&rdna4_alloc_total, aligned);
        return nil;
    }
    _dev = dev;
    _size = (NSUInteger)aligned;
    _cc = (unsigned)d.cpuCacheMode;
    _hz = d.hazardTrackingMode ? (unsigned)d.hazardTrackingMode : 1u;
    _purge = 2u;
    _pool = pool;
    RDNA4LOG("RDNA4SparseHeap %p: %lu bytes (%llu x 64 KiB tiles)", (__bridge void *)self,
             (unsigned long)_size, (unsigned long long)(aligned / RDNA4SP_TILE_BYTES));
    return self;
}

- (RDNA4SparseBackingPool *)rdna4SparseBackingPool { return _pool; }
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)td {
    NSError *e = nil;
    RDNA4SparseTexture *t = rdna4_sparse_texture_new(_dev, td, self, &e);
    if (!t) RDNA4LOG_WARN("sparseHeap newTextureWithDescriptor NIL: %s", e.localizedDescription.UTF8String);
    return t;
}
- (id)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)o {
    (void)len; (void)o;
    RDNA4_ONCE("sparseHeap newBufferWithLength:options: sparse heaps back sparse textures only; nil");
    return nil;
}
- (id)newBufferWithLength:(NSUInteger)l options:(MTLResourceOptions)o offset:(NSUInteger)off {
    (void)l; (void)o; (void)off; return nil;
}
- (id)newBufferWithLength:(NSUInteger)l options:(MTLResourceOptions)o atOffset:(NSUInteger)off {
    (void)l; (void)o; (void)off; return nil;
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off { (void)d; (void)off; return nil; }
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d atOffset:(NSUInteger)off { (void)d; (void)off; return nil; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)al { (void)al; return [_pool availableBytes]; }
- (NSUInteger)setPurgeableState:(NSUInteger)st { NSUInteger p = _purge; if (st >= 2 && st <= 4) _purge = st; return p; }
- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize { return [_pool usedBytes]; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)allocatedSize { return _size; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)_cc; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)_hz; }
- (NSUInteger)resourceOptions { return ((NSUInteger)MTLStorageModePrivate << 4) | _cc | ((NSUInteger)_hz << 8); }
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
- (MTLHeapType)type { return (MTLHeapType)RDNA4SP_HEAP_SPARSE; }
- (NSUInteger)protectionOptions { return 0; }
- (uint64_t)gpuAddress { return 0; }
- (uint64_t)memoryPoolId { return 0; }
- (NSString *)formattedDescription:(NSUInteger)indent {
    (void)indent;
    return [NSString stringWithFormat:@"<RDNA4SparseHeap: %p> size %lu used %lu label %@",
            (__bridge void *)self, (unsigned long)_size, (unsigned long)[self usedSize], _lbl];
}
@end

// Backing-pool helper for Private MTLHeapTypeAutomatic / MTLHeapTypePlacement heaps used for sparse tiles.
static const void *const rdna4_heap_sparse_pool_key = &rdna4_heap_sparse_pool_key;


@implementation RDNA4Heap (RDNA4SparseBacking)
- (RDNA4SparseBackingPool *)rdna4SparseBackingPoolWithError:(NSError **)err {
    if ([self storageMode] != MTLStorageModePrivate) {
        if (err) *err = rdna4_err(145, @"sparse tile backing requires a Private MTLHeap");
        return nil;
    }
    @synchronized (self) {
        RDNA4SparseBackingPool *existing = objc_getAssociatedObject(self, rdna4_heap_sparse_pool_key);
        if (existing) return existing;
        uint64_t cap = (uint64_t)[self size] & ~(RDNA4SP_TILE_BYTES - 1u);
        if (!cap) {
            if (err) *err = rdna4_err(145, @"heap size is smaller than one 64 KiB sparse tile");
            return nil;
        }
        // RDNA4Heap already accounted for _size in rdna4_heap_reserved / rdna4_alloc_total.
        RDNA4SparseBackingPool *created = [[RDNA4SparseBackingPool alloc] initWithCapacityBytes:cap ownsAccounting:NO error:err];
        if (created)
            objc_setAssociatedObject(self, rdna4_heap_sparse_pool_key, created, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return created;
    }
}
@end

static RDNA4SparseBackingPool *rdna4_heap_sparse_pool(id heap, NSError **err) {
    if (!heap) {
        if (err) *err = rdna4_err(145, @"sparse texture requires a backing MTLHeap");
        return nil;
    }
    if ([heap isKindOfClass:[RDNA4SparseHeap class]])
        return [(RDNA4SparseHeap *)heap rdna4SparseBackingPool];
    if ([heap isKindOfClass:[RDNA4Heap class]])
        return [(RDNA4Heap *)heap rdna4SparseBackingPoolWithError:err];
    if (err) *err = rdna4_err(145, @"unsupported heap class for sparse tile backing");
    return nil;
}

GARNET_INTERNAL BOOL rdna4_sparse_heap_valid_for_device(id heap, id device, uint64_t *total64kPagesOut) {
    if (total64kPagesOut) *total64kPagesOut = 0u;
    if (!heap || !device) return NO;
    if ([heap isKindOfClass:[RDNA4SparseHeap class]]) {
        RDNA4SparseHeap *sh = (RDNA4SparseHeap *)heap;
        if ([sh device] != device) return NO;
        if (total64kPagesOut) *total64kPagesOut = (uint64_t)[sh size] / RDNA4SP_TILE_BYTES;
        return YES;
    }
    if ([heap isKindOfClass:[RDNA4Heap class]]) {
        RDNA4Heap *rh = (RDNA4Heap *)heap;
        if ([rh device] != device || [rh storageMode] != MTLStorageModePrivate) return NO;
        if (total64kPagesOut) *total64kPagesOut = (uint64_t)[rh size] / RDNA4SP_TILE_BYTES;
        return YES;
    }
    return NO;
}

GARNET_INTERNAL __attribute__((unused)) id rdna4_sparse_heap_new(id dev, MTLHeapDescriptor *d, NSError **err) {
    NSError *localErr = nil;
    RDNA4SparseHeap *h = [[RDNA4SparseHeap alloc] initWithDevice:dev descriptor:d error:&localErr];
    if (!h) {
        RDNA4LOG_WARN("newHeapWithDescriptor(Sparse) NIL: %s", localErr.localizedDescription.UTF8String);
        if (err) *err = localErr;
    }
    return h;
}

// ---------------------------------------------------------------------------------------------------------------
// RDNA4SparseTexture: sparse subclass of RDNA4Texture (VK_IMAGE_CREATE_SPARSE_BINDING_BIT | SPARSE_RESIDENCY_BIT).
// ---------------------------------------------------------------------------------------------------------------

@implementation RDNA4SparseTexture
- (instancetype)initSparseWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(id)heap error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    if (!dev || !d || !heap) {
        if (err) *err = rdna4_err(146, @"sparse texture requires device, descriptor, and backing heap");
        return nil;
    }
    if (d.storageMode != MTLStorageModePrivate) {
        if (err) *err = rdna4_err(146, @"sparse textures require MTLStorageModePrivate");
        return nil;
    }
    if (!rdna4_radv_open(err)) return nil;
    const rdna4dc_metal3_caps m3 = rdna4_metal3_caps();
    const NSUInteger sc = d.sampleCount ? d.sampleCount : 1u;
    if (!rdna4sp_caps_support_texture(&m3, (uint64_t)d.textureType, (uint64_t)sc)) {
        if (err) *err = rdna4_err(146, [NSString stringWithFormat:@"sparse texture type %lu samples %lu not supported by RADV/kernel",
                                        (unsigned long)d.textureType, (unsigned long)sc]);
        return nil;
    }
    if (!rdna4sp_fmt_lookup((uint64_t)d.pixelFormat)) {
        if (err) *err = rdna4_err(146, [NSString stringWithFormat:@"pixel format %lu is not supported for sparse textures",
                                        (unsigned long)d.pixelFormat]);
        return nil;
    }
    RDNA4SparseBackingPool *pool = rdna4_heap_sparse_pool(heap, err);
    if (!pool) return nil;

    const rdna4_sparse_vk_fn_t *vk = rdna4_sparse_vk_fns();
    if (!vk || !vk->queueBindSparse || !vk->getImageSparseMemReqs) {
        if (err) *err = rdna4_err(146, @"Vulkan sparse image entry points are unavailable");
        return nil;
    }

    rdna4_heap_image_plan plan;
    if (!rdna4_heap_image_plan_make(d, NO, &plan, err)) return nil;

    VkImageCreateInfo ic = plan.create;
    ic.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
    if (m3.sparse_residency_aliased) ic.flags |= VK_IMAGE_CREATE_SPARSE_ALIASED_BIT;

    if (vkGetPhysicalDeviceImageFormatProperties) {
        VkImageFormatProperties ifp = {0};
        VkResult qr = vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, ic.format, ic.imageType,
                                                               ic.tiling, ic.usage, ic.flags, &ifp);
        if (qr != VK_SUCCESS && plan.canRT && !(d.usage & MTLTextureUsageRenderTarget)) {
            ic.usage &= ~(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
            qr = vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, ic.format, ic.imageType,
                                                          ic.tiling, ic.usage, ic.flags, &ifp);
        }
        if (qr != VK_SUCCESS) {
            if (err) *err = rdna4_err(146, [NSString stringWithFormat:@"RADV refuses sparse image format %d type %d usage 0x%x (vk %d)",
                                            ic.format, ic.imageType, ic.usage, qr]);
            return nil;
        }
    }

    _dev = dev;
    _w = d.width;
    _h = d.height;
    _pf = d.pixelFormat;
    _fmt = plan.fmt;
    _usage = d.usage;
    _layout = VK_IMAGE_LAYOUT_UNDEFINED;
    _swz = d.swizzle;
    _opts = ((NSUInteger)d.storageMode << 4) | (NSUInteger)d.cpuCacheMode | ((NSUInteger)d.hazardTrackingMode << 8);
    _is1D = plan.is1D;
    _arr1D = plan.arr1D;
    _layers = plan.td.layersIvar;
    _tdk = plan.td.kind;
    _is3D = plan.is3D;
    _levels = plan.levels;
    _depth = plan.depth;
    _samples = plan.samples;
    _aspects = plan.aspects;
    _imageFlags = ic.flags;
    _vkUsage = ic.usage;

    VkResult vr = vkCreateImage(RDNA4R.dev, &ic, NULL, &_img);
    if (vr != VK_SUCCESS || _img == VK_NULL_HANDLE) {
        _img = VK_NULL_HANDLE;
        if (err) *err = rdna4_err(147, [NSString stringWithFormat:@"vkCreateImage(sparse) = %d", vr]);
        return nil;
    }

    VkMemoryRequirements mr = {0};
    vkGetImageMemoryRequirements(RDNA4R.dev, _img, &mr);
    _spMemTypeBits = mr.memoryTypeBits;

    uint32_t reqCount = 0u;
    vk->getImageSparseMemReqs(RDNA4R.dev, _img, &reqCount, NULL);
    if (reqCount == 0u || reqCount > 8u) {
        vkDestroyImage(RDNA4R.dev, _img, NULL);
        _img = VK_NULL_HANDLE;
        if (err) *err = rdna4_err(147, [NSString stringWithFormat:@"vkGetImageSparseMemoryRequirements returned count %u", reqCount]);
        return nil;
    }
    VkSparseImageMemoryRequirements reqs[8];
    memset(reqs, 0, sizeof reqs);
    vk->getImageSparseMemReqs(RDNA4R.dev, _img, &reqCount, reqs);

    const uint32_t wantAspect = plan.isDS ? rdna4dp_view_aspect((unsigned)plan.aspects) : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkSparseImageMemoryRequirements *chosen = NULL;
    for (uint32_t i = 0; i < reqCount; i++) {
        if (reqs[i].formatProperties.aspectMask & wantAspect) { chosen = &reqs[i]; break; }
    }
    if (!chosen) {
        vkDestroyImage(RDNA4R.dev, _img, NULL);
        _img = VK_NULL_HANDLE;
        if (err) *err = rdna4_err(147, @"no matching aspect in VkSparseImageMemoryRequirements");
        return nil;
    }

    rdna4sp_image_layout spLay;
    if (!rdna4sp_compute_layout((uint64_t)d.textureType, (uint64_t)d.pixelFormat,
                                (uint32_t)d.width, (uint32_t)d.height, (uint32_t)plan.depth,
                                (uint32_t)plan.levels, plan.td.layers, plan.td.samples,
                                (chosen->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_ALIGNED_MIP_SIZE_BIT) != 0,
                                (chosen->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) != 0,
                                &spLay) ||
        !rdna4sp_layout_adopt_vk_reqs(&spLay,
                                      chosen->formatProperties.imageGranularity.width,
                                      chosen->formatProperties.imageGranularity.height,
                                      chosen->formatProperties.imageGranularity.depth,
                                      wantAspect,
                                      chosen->imageMipTailFirstLod,
                                      (uint64_t)chosen->imageMipTailSize,
                                      (uint64_t)chosen->imageMipTailOffset,
                                      (uint64_t)chosen->imageMipTailStride,
                                      (chosen->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) != 0) ||
        !rdna4sp_tex_init(&_spState, &spLay)) {
        vkDestroyImage(RDNA4R.dev, _img, NULL);
        _img = VK_NULL_HANDLE;
        if (err) *err = rdna4_err(147, @"failed to initialize sparse texture residency table");
        return nil;
    }

    _hasStorageUsage = plan.wantSt;
    VkComponentMapping cm = rdna4_view_map(_fmt, _swz);
    _viewSwz = !rdna4_is_identity_map(&cm);
    VkImageViewCreateInfo vc = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = _img,
        .viewType = (VkImageViewType)plan.td.viewType,
        .format = _fmt->vk,
        .components = cm,
        .subresourceRange = { wantAspect, 0u, (uint32_t)_levels, 0u, plan.td.layers },
    };
    vr = rdna4_create_image_view(&vc, _vkUsage, _imageFlags, _fmt, &_view);
    if (vr != VK_SUCCESS || _view == VK_NULL_HANDLE) {
        _view = VK_NULL_HANDLE;
        rdna4sp_tex_destroy(&_spState);
        vkDestroyImage(RDNA4R.dev, _img, NULL);
        _img = VK_NULL_HANDLE;
        if (err) *err = rdna4_err(148, [NSString stringWithFormat:@"vkCreateImageView(sparse) = %d", vr]);
        return nil;
    }

    pthread_mutex_init(&_spMu, NULL);
    _spMuInit = YES;
    _spHeap = heap;
    _spPool = pool;
    RDNA4LOGR("RDNA4SparseTexture %p: %lux%lux%lu pf %lu mips %lu layers %u tile %llux%llux%llu firstTail %u tailBytes %llu",
              (__bridge void *)self, (unsigned long)_w, (unsigned long)_h, (unsigned long)_depth,
              (unsigned long)_pf, (unsigned long)_levels, plan.td.layers,
              (unsigned long long)_spState.layout.granularity.width,
              (unsigned long long)_spState.layout.granularity.height,
              (unsigned long long)_spState.layout.granularity.depth,
              _spState.layout.mip_tail_first_lod, (unsigned long long)_spState.layout.mip_tail_size);
    return self;
}

- (void)dealloc {
    const uint64_t v4Wait = (atomic_load_explicit(&_v4HeapIdx, memory_order_acquire) ||
                             atomic_load_explicit(&_v4LevelBase, memory_order_relaxed))
        ? rdna4_v4_texture_release(self) : 0ull;
    if (v4Wait) (void)rdna4_fence_wait_serial(v4Wait, 2000000000ULL);
    // Destroy image views & sparse VkImage FIRST so RADV tears down the PRT VA range
    // before physical 64 KiB slots are returned to _spPool for reuse.
    if (RDNA4R.ok && RDNA4R.dev) {
        for (NSNumber *lvv in _lvViews.allValues)
            vkDestroyImageView(RDNA4R.dev, (VkImageView)(uintptr_t)lvv.unsignedLongLongValue, NULL);
        [_lvViews removeAllObjects];
        if (_view != VK_NULL_HANDLE) { vkDestroyImageView(RDNA4R.dev, _view, NULL); _view = VK_NULL_HANDLE; }
        if (_img != VK_NULL_HANDLE) { vkDestroyImage(RDNA4R.dev, _img, NULL); _img = VK_NULL_HANDLE; }
    }
    if (_spMuInit) pthread_mutex_lock(&_spMu);
    if (_spPool) {
        pthread_mutex_t *pmu = [_spPool mutex];
        pthread_mutex_lock(pmu);
        rdna4sp_tex_release_all_slots(&_spState, [_spPool pool]);
        pthread_mutex_unlock(pmu);
    } else {
        rdna4sp_tex_release_all_slots(&_spState, NULL);
    }
    rdna4sp_tex_destroy(&_spState);
    rdna4mtl4_sparse_tex_placement_destroy(&_spPlacement);
    if (_spMuInit) {
        pthread_mutex_unlock(&_spMu);
        pthread_mutex_destroy(&_spMu);
    }
}

- (BOOL)isSparse { return YES; }
- (NSUInteger)firstMipmapInTail { return (NSUInteger)_spState.layout.mip_tail_first_lod; }
- (NSUInteger)tailSizeInBytes { return (NSUInteger)_spState.layout.mip_tail_size; }
- (NSUInteger)allocatedSize {
    if (!_spMuInit) return 0;
    pthread_mutex_lock(&_spMu);
    uint64_t bytes = (_spState.mapped_tile_count + _spPlacement.mapped_count) * RDNA4SP_TILE_BYTES;
    pthread_mutex_unlock(&_spMu);
    return (NSUInteger)bytes;
}
- (id)heap { return _spHeap; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (const rdna4sp_texture_state *)rdna4SparseState { return &_spState; }

- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)lvl slice:(NSUInteger)slice
            withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    (void)r; (void)lvl; (void)slice; (void)bytes; (void)bpr; (void)bpi;
    RDNA4LOG_WARN("replaceRegion: refused on Private sparse texture %p", (__bridge void *)self);
}
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi
      fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)lvl slice:(NSUInteger)slice {
    (void)dst; (void)bpr; (void)bpi; (void)r; (void)lvl; (void)slice;
    RDNA4LOG_WARN("getBytes: refused on Private sparse texture %p", (__bridge void *)self);
}

- (BOOL)rdna4ValidateRegions:(const rdna4sp_region *)regions mipLevels:(const uint64_t *)mips
                      slices:(const uint64_t *)slices count:(size_t)count
                        mode:(MTLSparseTextureMappingMode)mode error:(NSError **)err {
    const char *why = NULL;
    uint64_t needed = 0u;
    pthread_mutex_lock(&_spMu);
    int rc = rdna4sp_count_needed_tiles(&_spState, (uint32_t)mode, regions, mips, slices, count, &needed, &why);
    pthread_mutex_unlock(&_spMu);
    if (rc != RDNA4SP_OK) {
        if (err) *err = rdna4_err(149, [NSString stringWithUTF8String:why ?: "invalid sparse mapping region"]);
        return NO;
    }
    return YES;
}

- (BOOL)rdna4ExecuteSparseMode:(MTLSparseTextureMappingMode)mode
                       regions:(const rdna4sp_region *)regions
                     mipLevels:(const uint64_t *)mips
                        slices:(const uint64_t *)slices
                         count:(size_t)count
                         error:(NSError **)err {
    if (count == 0u) return YES;
    if (!_spPool || _img == VK_NULL_HANDLE) {
        if (err) *err = rdna4_err(149, @"sparse texture has no live Vulkan image or backing pool");
        return NO;
    }

    rdna4sp_bind_plan plan;
    rdna4sp_plan_init(&plan);
    const char *why = NULL;
    pthread_mutex_t *pmu = [_spPool mutex];

    pthread_mutex_lock(&_spMu);
    uint64_t need = 0u;
    int rc = rdna4sp_count_needed_tiles(&_spState, (uint32_t)mode, regions, mips, slices, count, &need, &why);
    if (rc != RDNA4SP_OK) {
        pthread_mutex_unlock(&_spMu);
        if (err) *err = rdna4_err(149, [NSString stringWithUTF8String:why ?: "invalid sparse region"]);
        return NO;
    }
    pthread_mutex_lock(pmu);
    if (mode == MTLSparseTextureMappingModeMap && need > 0u &&
        ![_spPool ensureFreeTilesLocked:need memoryTypeBits:_spMemTypeBits error:err]) {
        pthread_mutex_unlock(pmu);
        pthread_mutex_unlock(&_spMu);
        return NO;
    }
    rc = rdna4sp_plan_prepare(&plan, &_spState, [_spPool pool], (uint32_t)mode,
                              regions, mips, slices, count, &why);
    if (rc != RDNA4SP_OK) {
        pthread_mutex_unlock(pmu);
        pthread_mutex_unlock(&_spMu);
        rdna4sp_plan_destroy(&plan);
        if (err) *err = rdna4_err(149, [NSString stringWithUTF8String:why ?: "sparse bind planning failed"]);
        return NO;
    }
    if (plan.n_image_ops == 0u && plan.n_opaque_ops == 0u) {
        rdna4sp_plan_commit(&plan, [_spPool pool]);
        pthread_mutex_unlock(pmu);
        pthread_mutex_unlock(&_spMu);
        rdna4sp_plan_destroy(&plan);
        return YES;
    }
    // Release pool mutex before submitting/waiting on GPU; _spMu stays held to serialize per-texture binds.
    pthread_mutex_unlock(pmu);

    VkSparseImageMemoryBind *vkImgBinds = NULL;
    VkSparseMemoryBind *vkOpaqueBinds = NULL;
    BOOL ok = YES;
    if (plan.n_image_ops > 0u) {
        vkImgBinds = (VkSparseImageMemoryBind *)malloc(plan.n_image_ops * sizeof(*vkImgBinds));
        if (!vkImgBinds) ok = NO;
        else {
            for (size_t i = 0; i < plan.n_image_ops; i++)
                vkImgBinds[i] = rdna4sp_to_vk_image_bind(&plan.image_ops[i]);
        }
    }
    if (ok && plan.n_opaque_ops > 0u) {
        vkOpaqueBinds = (VkSparseMemoryBind *)malloc(plan.n_opaque_ops * sizeof(*vkOpaqueBinds));
        if (!vkOpaqueBinds) ok = NO;
        else {
            for (size_t i = 0; i < plan.n_opaque_ops; i++)
                vkOpaqueBinds[i] = rdna4sp_to_vk_opaque_bind(&plan.opaque_ops[i]);
        }
    }

    BOOL unresolved = NO;
    if (!ok) {
        if (err) *err = rdna4_err(149, @"out of host memory building VkSparseImageMemoryBind arrays");
    } else {
        VkSparseImageMemoryBindInfo imgBindInfo = {
            .image = _img,
            .bindCount = (uint32_t)plan.n_image_ops,
            .pBinds = vkImgBinds,
        };
        VkSparseImageOpaqueMemoryBindInfo opaqueBindInfo = {
            .image = _img,
            .bindCount = (uint32_t)plan.n_opaque_ops,
            .pBinds = vkOpaqueBinds,
        };
        VkBindSparseInfo bi = rdna4sp_make_bind_sparse_info(
            plan.n_image_ops ? &imgBindInfo : NULL,
            plan.n_opaque_ops ? &opaqueBindInfo : NULL,
            0u, NULL, 0u, NULL);
        ok = rdna4_sparse_submit_bind(&bi, err, &unresolved);
    }

    free(vkImgBinds);
    free(vkOpaqueBinds);

    pthread_mutex_lock(pmu);
    if (ok) {
        rdna4sp_plan_commit(&plan, [_spPool pool]);
        if (_spPlacement.tiles) {
            for (size_t i = 0; i < count; ++i) {
                const uint32_t ml = (uint32_t)mips[i], sl = (uint32_t)slices[i];
                if (ml >= _spState.layout.mip_tail_first_lod) continue;
                const rdna4sp_region r = regions[i];
                for (uint64_t dz = 0; dz < r.size.depth; ++dz) {
                    for (uint64_t dy = 0; dy < r.size.height; ++dy) {
                        for (uint64_t dx = 0; dx < r.size.width; ++dx) {
                            uint64_t idx = 0u;
                            if (rdna4sp_tex_tile_index(&_spState, sl, ml,
                                                       (uint32_t)(r.origin.x + dx),
                                                       (uint32_t)(r.origin.y + dy),
                                                       (uint32_t)(r.origin.z + dz), &idx))
                                (void)rdna4mtl4_sparse_tex_placement_set(&_spPlacement, idx, (rdna4mtl4_sparse_buf_binding){0});
                        }
                    }
                }
            }
        }
    } else if (!unresolved) {
        rdna4sp_plan_rollback(&plan, &_spState, [_spPool pool]);
    } else {
        // Keep texture & pool retained on unresolved GPU fault so backing memory cannot be freed under flight.
        (void)CFBridgingRetain(self);
        (void)CFBridgingRetain(_spPool);
        plan.active = 0;
    }
    pthread_mutex_unlock(pmu);
    pthread_mutex_unlock(&_spMu);

    rdna4sp_plan_destroy(&plan);
    return ok;
}

- (BOOL)rdna4ExecutePlacementTextureUpdate:(MTLSparseTextureMappingMode)mode
                                    region:(rdna4sp_region)region
                                  mipLevel:(uint64_t)mipLevel
                                     slice:(uint64_t)slice
                                      heap:(id)heap
                                heapOffset:(uint64_t)heapOffset
                                     error:(NSError **)err {
    if (!region.size.width || !region.size.height || !region.size.depth) return YES;
    if (_img == VK_NULL_HANDLE) {
        if (err) *err = rdna4_err(149, @"sparse texture has no live Vulkan image");
        return NO;
    }
    if (mode == MTLSparseTextureMappingModeUnmap) {
        const char *why = NULL;
        pthread_mutex_lock(&_spMu);
        uint64_t needed = 0u;
        int rc = rdna4sp_count_needed_tiles(&_spState, RDNA4SP_MODE_UNMAP, &region, &mipLevel, &slice, 1u, &needed, &why);
        if (rc != RDNA4SP_OK) {
            pthread_mutex_unlock(&_spMu);
            if (err) *err = rdna4_err(149, [NSString stringWithUTF8String:why ?: "invalid placement sparse unmap region"]);
            return NO;
        }
        const uint32_t ml = (uint32_t)mipLevel, sl = (uint32_t)slice;
        const BOOL inTail = ml >= _spState.layout.mip_tail_first_lod;
        BOOL hasPlacement = NO;
        if (!inTail && _spPlacement.tiles) {
            for (uint64_t dz = 0; !hasPlacement && dz < region.size.depth; ++dz) {
                for (uint64_t dy = 0; !hasPlacement && dy < region.size.height; ++dy) {
                    for (uint64_t dx = 0; dx < region.size.width; ++dx) {
                        uint64_t idx = 0u;
                        rdna4mtl4_sparse_buf_binding cur = {0};
                        if (rdna4sp_tex_tile_index(&_spState, sl, ml,
                                                   (uint32_t)(region.origin.x + dx),
                                                   (uint32_t)(region.origin.y + dy),
                                                   (uint32_t)(region.origin.z + dz), &idx) &&
                            rdna4mtl4_sparse_tex_placement_get(&_spPlacement, idx, &cur)) {
                            hasPlacement = YES;
                            break;
                        }
                    }
                }
            }
        }
        if (!hasPlacement) {
            pthread_mutex_unlock(&_spMu);
            return [self rdna4ExecuteSparseMode:mode regions:&region mipLevels:&mipLevel slices:&slice count:1u error:err];
        }
        const uint32_t gw = (uint32_t)_spState.layout.granularity.width;
        const uint32_t gh = (uint32_t)_spState.layout.granularity.height;
        const uint32_t gd = (uint32_t)_spState.layout.granularity.depth;
        const uint32_t mw = rdna4sp_mip_dim(_spState.layout.width, ml);
        const uint32_t mhDim = rdna4sp_mip_dim(_spState.layout.height, ml);
        const uint32_t mdDim = _spState.layout.is_3d ? rdna4sp_mip_dim(_spState.layout.depth, ml) : 1u;
        const uint32_t ox = (uint32_t)region.origin.x * gw;
        const uint32_t oy = (uint32_t)region.origin.y * gh;
        const uint32_t oz = (uint32_t)region.origin.z * gd;
        const uint64_t rawW = region.size.width * (uint64_t)gw;
        const uint64_t rawH = region.size.height * (uint64_t)gh;
        const uint64_t rawD = region.size.depth * (uint64_t)gd;
        VkSparseImageMemoryBind unmapBind = {
            .subresource = { (VkImageAspectFlags)_spState.layout.aspect_mask, ml, sl },
            .offset = { (int32_t)ox, (int32_t)oy, (int32_t)oz },
            .extent = {
                rawW > (uint64_t)(mw - ox) ? (mw - ox) : (uint32_t)rawW,
                rawH > (uint64_t)(mhDim - oy) ? (mhDim - oy) : (uint32_t)rawH,
                rawD > (uint64_t)(mdDim - oz) ? (mdDim - oz) : (uint32_t)rawD,
            },
            .memory = VK_NULL_HANDLE, .memoryOffset = 0u, .flags = 0u,
        };
        VkSparseImageMemoryBindInfo imgInfo = { .image = _img, .bindCount = 1u, .pBinds = &unmapBind };
        VkBindSparseInfo bi = rdna4sp_make_bind_sparse_info(&imgInfo, NULL, 0u, NULL, 0u, NULL);
        BOOL unresolved = NO;
        BOOL ok = rdna4_sparse_submit_bind(&bi, err, &unresolved);
        if (ok) {
            if (_spPool) pthread_mutex_lock([_spPool mutex]);
            for (uint64_t dz = 0; dz < region.size.depth; ++dz) {
                for (uint64_t dy = 0; dy < region.size.height; ++dy) {
                    for (uint64_t dx = 0; dx < region.size.width; ++dx) {
                        uint64_t idx = 0u;
                        if (rdna4sp_tex_tile_index(&_spState, sl, ml,
                                                   (uint32_t)(region.origin.x + dx),
                                                   (uint32_t)(region.origin.y + dy),
                                                   (uint32_t)(region.origin.z + dz), &idx)) {
                            (void)rdna4mtl4_sparse_tex_placement_set(&_spPlacement, idx, (rdna4mtl4_sparse_buf_binding){0});
                            if (_spState.tile_slots && _spState.tile_slots[idx] != RDNA4SP_SLOT_UNMAPPED) {
                                if (_spPool) (void)rdna4sp_pool_free_slot([_spPool pool], _spState.tile_slots[idx]);
                                _spState.tile_slots[idx] = RDNA4SP_SLOT_UNMAPPED;
                                if (_spState.mapped_tile_count > 0u) --_spState.mapped_tile_count;
                            }
                        }
                    }
                }
            }
            if (_spPool) pthread_mutex_unlock([_spPool mutex]);
        } else if (unresolved) {
            (void)CFBridgingRetain(self);
        }
        pthread_mutex_unlock(&_spMu);
        return ok;
    }
    if (!heap) {
        return [self rdna4ExecuteSparseMode:mode regions:&region mipLevels:&mipLevel slices:&slice count:1u error:err];
    }
    RDNA4SparseBackingPool *targetPool = rdna4_heap_sparse_pool(heap, err);
    if (!targetPool) return NO;
    const char *why = NULL;
    pthread_mutex_lock(&_spMu);
    uint64_t needed = 0u;
    int rc = rdna4sp_count_needed_tiles(&_spState, RDNA4SP_MODE_MAP, &region, &mipLevel, &slice, 1u, &needed, &why);
    if (rc != RDNA4SP_OK) {
        pthread_mutex_unlock(&_spMu);
        if (err) *err = rdna4_err(149, [NSString stringWithUTF8String:why ?: "invalid placement sparse texture region"]);
        return NO;
    }
    const uint32_t ml = (uint32_t)mipLevel;
    const uint32_t sl = (uint32_t)slice;
    const BOOL inTail = ml >= _spState.layout.mip_tail_first_lod;
    const uint64_t tileCount = inTail
        ? (uint64_t)_spState.tail_pages_each
        : (region.size.width * region.size.height * region.size.depth);
    if (heapOffset > UINT64_MAX - tileCount) {
        pthread_mutex_unlock(&_spMu);
        if (err) *err = rdna4_err(149, @"placement sparse heapOffset overflow");
        return NO;
    }
    if (!inTail && _spState.total_non_tail_tiles > 0u && !_spPlacement.tiles &&
        !rdna4mtl4_sparse_tex_placement_init(&_spPlacement, _spState.total_non_tail_tiles)) {
        pthread_mutex_unlock(&_spMu);
        if (err) *err = rdna4_err(149, @"out of host memory allocating sparse texture placement map");
        return NO;
    }
    pthread_mutex_t *pmu = [targetPool mutex];
    pthread_mutex_lock(pmu);
    if (![targetPool ensureBackedCountLocked:(heapOffset + tileCount) memoryTypeBits:_spMemTypeBits error:err]) {
        pthread_mutex_unlock(pmu);
        pthread_mutex_unlock(&_spMu);
        return NO;
    }
    rdna4sp_tile_pool *tp = [targetPool pool];
    VkSparseImageMemoryBind *imgBinds = NULL;
    VkSparseMemoryBind *opaqueBinds = NULL;
    rdna4mtl4_sparse_buf_binding *pendingBindings = NULL;
    uint32_t nImg = 0u, nOpaque = 0u;
    BOOL ok = YES;
    const uint32_t poolTag = (uint32_t)(uintptr_t)(__bridge void *)targetPool;
    if (inTail) {
        opaqueBinds = (VkSparseMemoryBind *)calloc((size_t)tileCount, sizeof(*opaqueBinds));
        if (!opaqueBinds) ok = NO;
        const uint64_t baseOff = _spState.layout.mip_tail_offset +
            (_spState.layout.single_miptail ? 0u : (uint64_t)sl * _spState.layout.mip_tail_stride);
        for (uint64_t i = 0; ok && i < tileCount; ++i) {
            uint64_t mh = 0u, mo = 0u;
            if (!rdna4sp_pool_resolve_slot(tp, (uint32_t)(heapOffset + i), &mh, &mo)) { ok = NO; break; }
            opaqueBinds[nOpaque++] = (VkSparseMemoryBind){
                .resourceOffset = baseOff + i * RDNA4SP_TILE_BYTES,
                .size = RDNA4SP_TILE_BYTES,
                .memory = (VkDeviceMemory)(uintptr_t)mh,
                .memoryOffset = mo,
                .flags = 0u,
            };
        }
    } else {
        imgBinds = (VkSparseImageMemoryBind *)calloc((size_t)tileCount, sizeof(*imgBinds));
        pendingBindings = (rdna4mtl4_sparse_buf_binding *)calloc((size_t)tileCount, sizeof(*pendingBindings));
        if (!imgBinds || !pendingBindings) ok = NO;
        const uint32_t gw = (uint32_t)_spState.layout.granularity.width;
        const uint32_t gh = (uint32_t)_spState.layout.granularity.height;
        const uint32_t gd = (uint32_t)_spState.layout.granularity.depth;
        const uint32_t mw = rdna4sp_mip_dim(_spState.layout.width, ml);
        const uint32_t mhDim = rdna4sp_mip_dim(_spState.layout.height, ml);
        const uint32_t mdDim = _spState.layout.is_3d ? rdna4sp_mip_dim(_spState.layout.depth, ml) : 1u;
        uint64_t cursor = 0u;
        for (uint64_t dz = 0; ok && dz < region.size.depth; ++dz) {
            for (uint64_t dy = 0; ok && dy < region.size.height; ++dy) {
                for (uint64_t dx = 0; ok && dx < region.size.width; ++dx) {
                    uint64_t mh = 0u, mo = 0u;
                    if (!rdna4sp_pool_resolve_slot(tp, (uint32_t)(heapOffset + cursor), &mh, &mo)) { ok = NO; break; }
                    pendingBindings[cursor] = (rdna4mtl4_sparse_buf_binding){
                        .mem_handle = mh, .mem_offset = mo, .heap_tag = poolTag, .mapped = 1u,
                    };
                    const uint32_t ox = (uint32_t)(region.origin.x + dx) * gw;
                    const uint32_t oy = (uint32_t)(region.origin.y + dy) * gh;
                    const uint32_t oz = (uint32_t)(region.origin.z + dz) * gd;
                    imgBinds[nImg++] = (VkSparseImageMemoryBind){
                        .subresource = { (VkImageAspectFlags)_spState.layout.aspect_mask, ml, sl },
                        .offset = { (int32_t)ox, (int32_t)oy, (int32_t)oz },
                        .extent = {
                            gw > mw - ox ? mw - ox : gw,
                            gh > mhDim - oy ? mhDim - oy : gh,
                            gd > mdDim - oz ? mdDim - oz : gd,
                        },
                        .memory = (VkDeviceMemory)(uintptr_t)mh,
                        .memoryOffset = mo,
                        .flags = 0u,
                    };
                    ++cursor;
                }
            }
        }
    }
    pthread_mutex_unlock(pmu);
    BOOL unresolved = NO;
    if (!ok) {
        if (err) *err = rdna4_err(149, @"failed to resolve placement sparse heap tile memory");
    } else {
        VkSparseImageMemoryBindInfo imgInfo = { .image = _img, .bindCount = nImg, .pBinds = imgBinds };
        VkSparseImageOpaqueMemoryBindInfo opqInfo = { .image = _img, .bindCount = nOpaque, .pBinds = opaqueBinds };
        VkBindSparseInfo bi = rdna4sp_make_bind_sparse_info(nImg ? &imgInfo : NULL, nOpaque ? &opqInfo : NULL,
                                                            0u, NULL, 0u, NULL);
        ok = rdna4_sparse_submit_bind(&bi, err, &unresolved);
    }
    if (ok) {
        if (!inTail && _spState.total_non_tail_tiles > 0u) {
            if (!_spPlacement.tiles)
                (void)rdna4mtl4_sparse_tex_placement_init(&_spPlacement, _spState.total_non_tail_tiles);
            if (_spPlacement.tiles) {
                if (_spPool) pthread_mutex_lock([_spPool mutex]);
                uint64_t cursor = 0u;
                for (uint64_t dz = 0; dz < region.size.depth; ++dz) {
                    for (uint64_t dy = 0; dy < region.size.height; ++dy) {
                        for (uint64_t dx = 0; dx < region.size.width; ++dx) {
                            uint64_t idx = 0u;
                            if (rdna4sp_tex_tile_index(&_spState, sl, ml,
                                                       (uint32_t)(region.origin.x + dx),
                                                       (uint32_t)(region.origin.y + dy),
                                                       (uint32_t)(region.origin.z + dz), &idx)) {
                                if (_spState.tile_slots && _spState.tile_slots[idx] != RDNA4SP_SLOT_UNMAPPED) {
                                    if (_spPool) (void)rdna4sp_pool_free_slot([_spPool pool], _spState.tile_slots[idx]);
                                    _spState.tile_slots[idx] = RDNA4SP_SLOT_UNMAPPED;
                                    if (_spState.mapped_tile_count > 0u) --_spState.mapped_tile_count;
                                }
                                (void)rdna4mtl4_sparse_tex_placement_set(&_spPlacement, idx, pendingBindings[cursor]);
                            }
                            ++cursor;
                        }
                    }
                }
                if (_spPool) pthread_mutex_unlock([_spPool mutex]);
            }
        }
        if (targetPool != _spPool) {
            if (!_spExtraPools) _spExtraPools = [NSMutableSet set];
            [_spExtraPools addObject:targetPool];
        }
    } else if (unresolved) {
        (void)CFBridgingRetain(self);
        (void)CFBridgingRetain(targetPool);
    }
    free(pendingBindings);
    free(imgBinds);
    free(opaqueBinds);
    pthread_mutex_unlock(&_spMu);
    return ok;
}

- (BOOL)rdna4CopySparseMappingsFrom:(RDNA4SparseTexture *)source
                         srcRegions:(const rdna4sp_region *)srcRegions
                          srcLevels:(const uint64_t *)srcLevels
                          srcSlices:(const uint64_t *)srcSlices
                         dstOrigins:(const rdna4sp_origin *)dstOrigins
                          dstLevels:(const uint64_t *)dstLevels
                          dstSlices:(const uint64_t *)dstSlices
                              count:(size_t)count
                              error:(NSError **)err {
    if (!count) return YES;
    if (!source || !srcRegions || !srcLevels || !srcSlices || !dstOrigins || !dstLevels || !dstSlices) {
        if (err) *err = rdna4_err(149, @"invalid sparse texture mapping copy arguments");
        return NO;
    }
    if (_img == VK_NULL_HANDLE || source->_img == VK_NULL_HANDLE) {
        if (err) *err = rdna4_err(149, @"sparse texture mapping copy requires live sparse images");
        return NO;
    }
    const BOOL sameTex = (source == self);
    // Lock in deterministic pointer order to prevent ABBA deadlocks.
    RDNA4SparseTexture *firstLock = sameTex ? self : ((uintptr_t)source < (uintptr_t)self ? source : self);
    RDNA4SparseTexture *secondLock = sameTex ? nil : (firstLock == source ? self : source);
    pthread_mutex_lock(&firstLock->_spMu);
    if (secondLock) pthread_mutex_lock(&secondLock->_spMu);

    if (source->_spState.layout.granularity.width != _spState.layout.granularity.width ||
        source->_spState.layout.granularity.height != _spState.layout.granularity.height ||
        source->_spState.layout.granularity.depth != _spState.layout.granularity.depth) {
        if (secondLock) pthread_mutex_unlock(&secondLock->_spMu);
        pthread_mutex_unlock(&firstLock->_spMu);
        if (err) *err = rdna4_err(149, @"sparse texture copy requires matching tile granularity");
        return NO;
    }

    size_t totalTiles = 0u;
    for (size_t i = 0; i < count; ++i) {
        const rdna4sp_region sr = srcRegions[i];
        if (!sr.size.width || !sr.size.height || !sr.size.depth) continue;
        if (srcLevels[i] >= source->_spState.layout.mip_tail_first_lod ||
            dstLevels[i] >= _spState.layout.mip_tail_first_lod ||
            srcSlices[i] >= source->_spState.layout.array_layers ||
            dstSlices[i] >= _spState.layout.array_layers) {
            if (secondLock) pthread_mutex_unlock(&secondLock->_spMu);
            pthread_mutex_unlock(&firstLock->_spMu);
            if (err) *err = rdna4_err(149, @"sparse texture copy level or slice out of non-tail bounds");
            return NO;
        }
        const uint32_t sml = (uint32_t)srcLevels[i], dml = (uint32_t)dstLevels[i];
        if (sr.origin.x + sr.size.width > source->_spState.mip_tx[sml] ||
            sr.origin.y + sr.size.height > source->_spState.mip_ty[sml] ||
            sr.origin.z + sr.size.depth > source->_spState.mip_tz[sml] ||
            dstOrigins[i].x + sr.size.width > _spState.mip_tx[dml] ||
            dstOrigins[i].y + sr.size.height > _spState.mip_ty[dml] ||
            dstOrigins[i].z + sr.size.depth > _spState.mip_tz[dml]) {
            if (secondLock) pthread_mutex_unlock(&secondLock->_spMu);
            pthread_mutex_unlock(&firstLock->_spMu);
            if (err) *err = rdna4_err(149, @"sparse texture copy region exceeds mip tile dimensions");
            return NO;
        }
        totalTiles += (size_t)(sr.size.width * sr.size.height * sr.size.depth);
    }
    if (!totalTiles) {
        if (secondLock) pthread_mutex_unlock(&secondLock->_spMu);
        pthread_mutex_unlock(&firstLock->_spMu);
        return YES;
    }
    if (_spState.total_non_tail_tiles > 0u && !_spPlacement.tiles &&
        !rdna4mtl4_sparse_tex_placement_init(&_spPlacement, _spState.total_non_tail_tiles)) {
        if (secondLock) pthread_mutex_unlock(&secondLock->_spMu);
        pthread_mutex_unlock(&firstLock->_spMu);
        if (err) *err = rdna4_err(149, @"out of host memory allocating sparse texture placement map");
        return NO;
    }

    VkSparseImageMemoryBind *binds = (VkSparseImageMemoryBind *)calloc(totalTiles, sizeof(*binds));
    rdna4mtl4_sparse_buf_binding *copiedBindings = (rdna4mtl4_sparse_buf_binding *)calloc(totalTiles, sizeof(*copiedBindings));
    uint64_t *dstIndices = (uint64_t *)calloc(totalTiles, sizeof(*dstIndices));
    if (!binds || !copiedBindings || !dstIndices) {
        free(binds); free(copiedBindings); free(dstIndices);
        if (secondLock) pthread_mutex_unlock(&secondLock->_spMu);
        pthread_mutex_unlock(&firstLock->_spMu);
        if (err) *err = rdna4_err(149, @"out of host memory for sparse texture copy binds");
        return NO;
    }
    const uint32_t gw = (uint32_t)_spState.layout.granularity.width;
    const uint32_t gh = (uint32_t)_spState.layout.granularity.height;
    const uint32_t gd = (uint32_t)_spState.layout.granularity.depth;
    uint32_t bindCount = 0u;
    if (source->_spPool) pthread_mutex_lock([source->_spPool mutex]);
    const rdna4sp_tile_pool *srcPool = source->_spPool ? [source->_spPool pool] : NULL;
    const uint32_t srcPoolTag = source->_spPool ? (uint32_t)(uintptr_t)(__bridge void *)source->_spPool : 0u;
    for (size_t i = 0; i < count; ++i) {
        const rdna4sp_region sr = srcRegions[i];
        const uint32_t sml = (uint32_t)srcLevels[i], ssl = (uint32_t)srcSlices[i];
        const uint32_t dml = (uint32_t)dstLevels[i], dsl = (uint32_t)dstSlices[i];
        const uint32_t dmw = rdna4sp_mip_dim(_spState.layout.width, dml);
        const uint32_t dmh = rdna4sp_mip_dim(_spState.layout.height, dml);
        const uint32_t dmd = _spState.layout.is_3d ? rdna4sp_mip_dim(_spState.layout.depth, dml) : 1u;
        for (uint64_t dz = 0; dz < sr.size.depth; ++dz) {
            for (uint64_t dy = 0; dy < sr.size.height; ++dy) {
                for (uint64_t dx = 0; dx < sr.size.width; ++dx) {
                    uint64_t sIdx = 0u, dIdx = 0u;
                    (void)rdna4sp_tex_tile_index(&source->_spState, ssl, sml,
                                                 (uint32_t)(sr.origin.x + dx),
                                                 (uint32_t)(sr.origin.y + dy),
                                                 (uint32_t)(sr.origin.z + dz), &sIdx);
                    (void)rdna4sp_tex_tile_index(&_spState, dsl, dml,
                                                 (uint32_t)(dstOrigins[i].x + dx),
                                                 (uint32_t)(dstOrigins[i].y + dy),
                                                 (uint32_t)(dstOrigins[i].z + dz), &dIdx);
                    rdna4mtl4_sparse_buf_binding resolved = {0};
                    if (!rdna4mtl4_sparse_tex_placement_get(&source->_spPlacement, sIdx, &resolved)) {
                        if (srcPool && source->_spState.tile_slots &&
                            source->_spState.tile_slots[sIdx] != RDNA4SP_SLOT_UNMAPPED) {
                            uint64_t mh = 0u, mo = 0u;
                            if (rdna4sp_pool_resolve_slot(srcPool, source->_spState.tile_slots[sIdx], &mh, &mo)) {
                                resolved = (rdna4mtl4_sparse_buf_binding){
                                    .mem_handle = mh, .mem_offset = mo, .heap_tag = srcPoolTag, .mapped = 1u,
                                };
                            }
                        }
                    }
                    copiedBindings[bindCount] = resolved;
                    dstIndices[bindCount] = dIdx;
                    const uint32_t ox = (uint32_t)(dstOrigins[i].x + dx) * gw;
                    const uint32_t oy = (uint32_t)(dstOrigins[i].y + dy) * gh;
                    const uint32_t oz = (uint32_t)(dstOrigins[i].z + dz) * gd;
                    binds[bindCount++] = (VkSparseImageMemoryBind){
                        .subresource = { (VkImageAspectFlags)_spState.layout.aspect_mask, dml, dsl },
                        .offset = { (int32_t)ox, (int32_t)oy, (int32_t)oz },
                        .extent = {
                            gw > dmw - ox ? dmw - ox : gw,
                            gh > dmh - oy ? dmh - oy : gh,
                            gd > dmd - oz ? dmd - oz : gd,
                        },
                        .memory = resolved.mapped ? (VkDeviceMemory)(uintptr_t)resolved.mem_handle : VK_NULL_HANDLE,
                        .memoryOffset = resolved.mapped ? resolved.mem_offset : 0u,
                        .flags = 0u,
                    };
                }
            }
        }
    }
    if (source->_spPool) pthread_mutex_unlock([source->_spPool mutex]);

    VkSparseImageMemoryBindInfo imgInfo = { .image = _img, .bindCount = bindCount, .pBinds = binds };
    VkBindSparseInfo bi = rdna4sp_make_bind_sparse_info(&imgInfo, NULL, 0u, NULL, 0u, NULL);
    BOOL unresolved = NO;
    BOOL ok = rdna4_sparse_submit_bind(&bi, err, &unresolved);
    if (ok) {
        if (!_spPlacement.tiles && _spState.total_non_tail_tiles > 0u)
            (void)rdna4mtl4_sparse_tex_placement_init(&_spPlacement, _spState.total_non_tail_tiles);
        if (_spPlacement.tiles) {
            if (_spPool) pthread_mutex_lock([_spPool mutex]);
            for (uint32_t k = 0; k < bindCount; ++k) {
                const uint64_t dIdx = dstIndices[k];
                if (_spState.tile_slots && _spState.tile_slots[dIdx] != RDNA4SP_SLOT_UNMAPPED) {
                    if (_spPool) (void)rdna4sp_pool_free_slot([_spPool pool], _spState.tile_slots[dIdx]);
                    _spState.tile_slots[dIdx] = RDNA4SP_SLOT_UNMAPPED;
                    if (_spState.mapped_tile_count > 0u) --_spState.mapped_tile_count;
                }
                (void)rdna4mtl4_sparse_tex_placement_set(&_spPlacement, dIdx, copiedBindings[k]);
            }
            if (_spPool) pthread_mutex_unlock([_spPool mutex]);
        }
        if (source->_spPool && source->_spPool != _spPool) {
            if (!_spExtraPools) _spExtraPools = [NSMutableSet set];
            [_spExtraPools addObject:source->_spPool];
        }
        if (source->_spExtraPools.count) {
            if (!_spExtraPools) _spExtraPools = [NSMutableSet set];
            [_spExtraPools unionSet:source->_spExtraPools];
        }
    } else if (unresolved) {
        (void)CFBridgingRetain(self);
        if (source->_spPool) (void)CFBridgingRetain(source->_spPool);
        if (source->_spExtraPools.count) (void)CFBridgingRetain(source->_spExtraPools);
    }
    free(binds);
    free(copiedBindings);
    free(dstIndices);
    if (secondLock) pthread_mutex_unlock(&secondLock->_spMu);
    pthread_mutex_unlock(&firstLock->_spMu);
    return ok;
}
@end

// ---------------------------------------------------------------------------------------------------------------
// RDNA4SparseBuffer: Metal 4 placement-sparse buffer over Vulkan VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT.
// ---------------------------------------------------------------------------------------------------------------

typedef struct {
    VkSparseMemoryBind *binds;
    size_t count, cap;
} rdna4_sparse_buf_bind_vec_t;

static bool rdna4_sparse_buf_bind_push(const VkSparseMemoryBind *bind, void *ctx) {
    rdna4_sparse_buf_bind_vec_t *v = (rdna4_sparse_buf_bind_vec_t *)ctx;
    if (v->count == v->cap) {
        size_t ncap = v->cap ? v->cap * 2u : 8u;
        VkSparseMemoryBind *nb = (VkSparseMemoryBind *)realloc(v->binds, ncap * sizeof(*nb));
        if (!nb) return false;
        v->binds = nb;
        v->cap = ncap;
    }
    v->binds[v->count++] = *bind;
    return true;
}

@implementation RDNA4SparseBuffer {
    rdna4mtl4_sparse_buf_state _spBufState;
    uint32_t _spBufMemTypeBits;
    pthread_mutex_t _spBufMu;
    BOOL _spBufMuInit;
    NSMutableSet<RDNA4SparseBackingPool *> *_spPools;
}

- (instancetype)initSparseWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                      sparsePageSize:(NSInteger)sparsePageSize error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    if (!dev || !len || ((opts >> 4) & 0xFu) != MTLStorageModePrivate) {
        if (err) *err = rdna4_err(146, @"placement sparse buffers require non-zero length and MTLStorageModePrivate");
        return nil;
    }
    if (!rdna4_radv_open(err)) return nil;
    const rdna4dc_metal3_caps m3 = rdna4_metal3_caps();
    if (!m3.sparse_binding || !m3.sparse_residency_buffer) {
        if (err) *err = rdna4_err(146, @"RADV sparse buffer residency is unavailable");
        return nil;
    }
    if (!rdna4mtl4_sparse_buf_init(&_spBufState, (uint64_t)len, (int64_t)sparsePageSize)) {
        if (err) *err = rdna4_err(146, @"unsupported placement sparse page size or length");
        return nil;
    }
    VkBufferCreateInfo bc = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT |
                 (m3.sparse_residency_aliased ? VK_BUFFER_CREATE_SPARSE_ALIASED_BIT : 0u),
        .size = (VkDeviceSize)(_spBufState.page_count * RDNA4MTL4_SPARSE_TILE_BYTES),
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                 (RDNA4R.bufferAddress ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkResult vr = vkCreateBuffer(RDNA4R.dev, &bc, NULL, &_vkbuf);
    if (vr != VK_SUCCESS || _vkbuf == VK_NULL_HANDLE) {
        _vkbuf = VK_NULL_HANDLE;
        rdna4mtl4_sparse_buf_destroy(&_spBufState);
        if (err) *err = rdna4_err(147, [NSString stringWithFormat:@"vkCreateBuffer(sparse) = %d", vr]);
        return nil;
    }
    VkMemoryRequirements mr = {0};
    vkGetBufferMemoryRequirements(RDNA4R.dev, _vkbuf, &mr);
    _spBufMemTypeBits = mr.memoryTypeBits;
    if (RDNA4R.bufferAddress) {
        VkBufferDeviceAddressInfo address = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = _vkbuf };
        _gpuAddress = rdna4_vkGetBufferAddress(RDNA4R.dev, &address);
        if (!_gpuAddress) {
            vkDestroyBuffer(RDNA4R.dev, _vkbuf, NULL);
            _vkbuf = VK_NULL_HANDLE;
            rdna4mtl4_sparse_buf_destroy(&_spBufState);
            if (err) *err = rdna4_err(147, @"Vulkan returned a zero GPU address for sparse buffer");
            return nil;
        }
    }
    _dev = dev;
    _len = len;
    _opts = opts;
    _noacct = YES;
    _spPools = [NSMutableSet set];
    pthread_mutex_init(&_spBufMu, NULL);
    _spBufMuInit = YES;
    return self;
}

- (void)dealloc {
    if (_spBufMuInit) pthread_mutex_lock(&_spBufMu);
    rdna4mtl4_sparse_buf_destroy(&_spBufState);
    if (_spBufMuInit) {
        pthread_mutex_unlock(&_spBufMu);
        pthread_mutex_destroy(&_spBufMu);
    }
}

- (NSUInteger)rdna4SparsePageMultiplier { return (NSUInteger)_spBufState.page_mult; }

- (NSUInteger)allocatedSize {
    if (!_spBufMuInit) return 0;
    pthread_mutex_lock(&_spBufMu);
    uint64_t bytes = _spBufState.mapped_pages * RDNA4MTL4_SPARSE_TILE_BYTES;
    pthread_mutex_unlock(&_spBufMu);
    return (NSUInteger)bytes;
}

- (BOOL)rdna4ValidateSparseUpdateMode:(MTLSparseTextureMappingMode)mode
                                range:(NSRange)tileRange
                                 heap:(id)heap
                           heapOffset:(NSUInteger)heapOffset
                                error:(NSError **)err {
    uint64_t heapPages = 0u;
    BOOL hasHeap = NO;
    if (heap) {
        if (!rdna4_sparse_heap_valid_for_device(heap, _dev, &heapPages)) {
            if (err) *err = rdna4_err(149, @"sparse buffer update requires a Private sparse/placement heap on the same device");
            return NO;
        }
        hasHeap = YES;
    }
    pthread_mutex_lock(&_spBufMu);
    bool ok = rdna4mtl4_sparse_buf_validate_update(&_spBufState, (uint32_t)mode,
                                                   (uint64_t)tileRange.location, (uint64_t)tileRange.length,
                                                   (uint64_t)heapOffset, heapPages, hasHeap);
    pthread_mutex_unlock(&_spBufMu);
    if (!ok && err) *err = rdna4_err(149, @"invalid sparse buffer mapping update range or heap offset");
    return ok ? YES : NO;
}

- (BOOL)rdna4UpdateSparseRange:(NSRange)tileRange
                          mode:(MTLSparseTextureMappingMode)mode
                          heap:(id)heap
                    heapOffset:(NSUInteger)heapOffset
                         error:(NSError **)err {
    if (!tileRange.length) return YES;
    if (_vkbuf == VK_NULL_HANDLE) {
        if (err) *err = rdna4_err(149, @"sparse buffer has no live Vulkan buffer");
        return NO;
    }
    uint64_t heapPages = 0u;
    RDNA4SparseBackingPool *pool = nil;
    if (mode == MTLSparseTextureMappingModeMap) {
        if (!rdna4_sparse_heap_valid_for_device(heap, _dev, &heapPages)) {
            if (err) *err = rdna4_err(149, @"sparse buffer map requires a valid heap on the same device");
            return NO;
        }
        pool = rdna4_heap_sparse_pool(heap, err);
        if (!pool) return NO;
    }
    pthread_mutex_lock(&_spBufMu);
    if (!rdna4mtl4_sparse_buf_validate_update(&_spBufState, (uint32_t)mode,
                                              (uint64_t)tileRange.location, (uint64_t)tileRange.length,
                                              (uint64_t)heapOffset, heapPages, pool != nil)) {
        pthread_mutex_unlock(&_spBufMu);
        if (err) *err = rdna4_err(149, @"sparse buffer mapping update out of bounds");
        return NO;
    }
    rdna4mtl4_sparse_buf_snapshot snap = {0};
    if (!rdna4mtl4_sparse_buf_snapshot_take(&_spBufState, (uint64_t)tileRange.location, (uint64_t)tileRange.length, &snap)) {
        pthread_mutex_unlock(&_spBufMu);
        if (err) *err = rdna4_err(149, @"out of host memory snapshotting sparse buffer state");
        return NO;
    }
    const uint64_t mult = _spBufState.page_mult;
    const uint64_t totalPages = (uint64_t)tileRange.length * mult;
    const uint64_t heapStart = (uint64_t)heapOffset * mult;
    rdna4_sparse_buf_bind_vec_t vec = {0};
    BOOL ok = YES;
    if (mode == MTLSparseTextureMappingModeUnmap) {
        ok = rdna4mtl4_sparse_buf_apply_update(&_spBufState, RDNA4MTL4_SPARSE_MODE_UNMAP,
                                               (uint64_t)tileRange.location, (uint64_t)tileRange.length,
                                               0u, 0u, 0u, 0u, 0u,
                                               rdna4_sparse_buf_bind_push, &vec);
    } else {
        pthread_mutex_t *pmu = [pool mutex];
        pthread_mutex_lock(pmu);
        ok = [pool ensureBackedCountLocked:(heapStart + totalPages) memoryTypeBits:_spBufMemTypeBits error:err];
        rdna4sp_tile_pool *tp = [pool pool];
        const uint64_t bufFirst = (uint64_t)tileRange.location * mult;
        for (uint64_t i = 0; ok && i < totalPages; ++i) {
            uint64_t mh = 0u, mo = 0u;
            if (!rdna4sp_pool_resolve_slot(tp, (uint32_t)(heapStart + i), &mh, &mo)) { ok = NO; break; }
            rdna4mtl4_sparse_buf_binding *slot = &_spBufState.pages[bufFirst + i];
            if (!slot->mapped) ++_spBufState.mapped_pages;
            slot->mem_handle = mh;
            slot->mem_offset = mo;
            slot->heap_tag = (uint32_t)(uintptr_t)(__bridge void *)pool;
            slot->mapped = 1u;
        }
        pthread_mutex_unlock(pmu);
        if (ok) ok = rdna4mtl4_sparse_buf_emit_range(&_spBufState, bufFirst, totalPages,
                                                     rdna4_sparse_buf_bind_push, &vec);
    }
    BOOL unresolved = NO;
    if (ok && vec.count) {
        VkSparseBufferMemoryBindInfo bufInfo = { .buffer = _vkbuf, .bindCount = (uint32_t)vec.count, .pBinds = vec.binds };
        VkBindSparseInfo bi = { .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 1u, .pBufferBinds = &bufInfo };
        ok = rdna4_sparse_submit_bind(&bi, err, &unresolved);
    }
    free(vec.binds);
    if (ok) {
        if (pool) [_spPools addObject:pool];
    } else if (!unresolved) {
        rdna4mtl4_sparse_buf_snapshot_restore(&_spBufState, &snap);
    } else {
        (void)CFBridgingRetain(self);
        if (pool) (void)CFBridgingRetain(pool);
    }
    rdna4mtl4_sparse_buf_snapshot_free(&snap);
    pthread_mutex_unlock(&_spBufMu);
    return ok;
}

- (BOOL)rdna4ValidateSparseCopyFrom:(RDNA4SparseBuffer *)source
                        sourceRange:(NSRange)sourceRange
                  destinationOffset:(NSUInteger)dstOffset
                              error:(NSError **)err {
    if (!source || source->_dev != _dev) {
        if (err) *err = rdna4_err(149, @"sparse buffer copy requires buffers on the same device");
        return NO;
    }
    const BOOL same = (source == self);
    RDNA4SparseBuffer *firstLock = same ? self : ((uintptr_t)source < (uintptr_t)self ? source : self);
    RDNA4SparseBuffer *secondLock = same ? nil : (firstLock == source ? self : source);
    pthread_mutex_lock(&firstLock->_spBufMu);
    if (secondLock) pthread_mutex_lock(&secondLock->_spBufMu);
    bool ok = rdna4mtl4_sparse_buf_validate_copy(&source->_spBufState, &_spBufState,
                                                 (uint64_t)sourceRange.location, (uint64_t)sourceRange.length,
                                                 (uint64_t)dstOffset);
    if (secondLock) pthread_mutex_unlock(&secondLock->_spBufMu);
    pthread_mutex_unlock(&firstLock->_spBufMu);
    if (!ok && err) *err = rdna4_err(149, @"invalid sparse buffer mapping copy range");
    return ok ? YES : NO;
}

- (BOOL)rdna4CopySparseRange:(NSRange)sourceRange
                  fromBuffer:(RDNA4SparseBuffer *)source
                    toOffset:(NSUInteger)dstOffset
                       error:(NSError **)err {
    if (!sourceRange.length) return YES;
    if (!source || _vkbuf == VK_NULL_HANDLE || source->_vkbuf == VK_NULL_HANDLE) {
        if (err) *err = rdna4_err(149, @"sparse buffer copy requires live sparse buffers");
        return NO;
    }
    const BOOL same = (source == self);
    RDNA4SparseBuffer *firstLock = same ? self : ((uintptr_t)source < (uintptr_t)self ? source : self);
    RDNA4SparseBuffer *secondLock = same ? nil : (firstLock == source ? self : source);
    pthread_mutex_lock(&firstLock->_spBufMu);
    if (secondLock) pthread_mutex_lock(&secondLock->_spBufMu);
    rdna4mtl4_sparse_buf_snapshot snap = {0};
    if (!rdna4mtl4_sparse_buf_validate_copy(&source->_spBufState, &_spBufState,
                                            (uint64_t)sourceRange.location, (uint64_t)sourceRange.length,
                                            (uint64_t)dstOffset) ||
        !rdna4mtl4_sparse_buf_snapshot_take(&_spBufState, (uint64_t)dstOffset, (uint64_t)sourceRange.length, &snap)) {
        if (secondLock) pthread_mutex_unlock(&secondLock->_spBufMu);
        pthread_mutex_unlock(&firstLock->_spBufMu);
        if (err) *err = rdna4_err(149, @"sparse buffer mapping copy validation or snapshot failed");
        return NO;
    }
    rdna4_sparse_buf_bind_vec_t vec = {0};
    BOOL ok = rdna4mtl4_sparse_buf_apply_copy(&source->_spBufState, &_spBufState,
                                              (uint64_t)sourceRange.location, (uint64_t)sourceRange.length,
                                              (uint64_t)dstOffset, rdna4_sparse_buf_bind_push, &vec);
    BOOL unresolved = NO;
    if (ok && vec.count) {
        VkSparseBufferMemoryBindInfo bufInfo = { .buffer = _vkbuf, .bindCount = (uint32_t)vec.count, .pBinds = vec.binds };
        VkBindSparseInfo bi = { .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 1u, .pBufferBinds = &bufInfo };
        ok = rdna4_sparse_submit_bind(&bi, err, &unresolved);
    } else if (!ok && err) {
        *err = rdna4_err(149, @"sparse buffer mapping copy validation failed");
    }
    free(vec.binds);
    if (ok) {
        if (!same) [_spPools unionSet:source->_spPools];
    } else if (!unresolved) {
        rdna4mtl4_sparse_buf_snapshot_restore(&_spBufState, &snap);
    } else {
        (void)CFBridgingRetain(self);
        (void)CFBridgingRetain(source);
    }
    rdna4mtl4_sparse_buf_snapshot_free(&snap);
    if (secondLock) pthread_mutex_unlock(&secondLock->_spBufMu);
    pthread_mutex_unlock(&firstLock->_spBufMu);
    return ok;
}
@end

GARNET_INTERNAL __attribute__((unused)) id rdna4_sparse_buffer_new(id dev, NSUInteger len, MTLResourceOptions opts,
                                                                   NSInteger sparsePageSize, NSError **err) {
    return [[RDNA4SparseBuffer alloc] initSparseWithDevice:dev length:len options:opts sparsePageSize:sparsePageSize error:err];
}

static RDNA4SparseTexture *rdna4_sparse_texture_new(id dev, MTLTextureDescriptor *d, id heap, NSError **err) {
    return [[RDNA4SparseTexture alloc] initSparseWithDevice:dev descriptor:d heap:heap error:err];
}

// ---------------------------------------------------------------------------------------------------------------
// RDNA4ResourceStateEncoder: MTLResourceStateCommandEncoder implementation backed by ordered vkQueueBindSparse.
// ---------------------------------------------------------------------------------------------------------------

@implementation RDNA4SparsePendingOp
- (void)dealloc {
    free(regions);
    free(mips);
    free(slices);
}
@end


@implementation RDNA4ResourceStateEncoder
+ (void)initialize {
    if (self == [RDNA4ResourceStateEncoder class]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            const char *n[] = { "MTLResourceStateCommandEncoder", "MTLCommandEncoder" };
            rdna4_add_protocols(self, n, 2, "RDNA4ResourceStateEncoder");
        });
    }
}
RDNA4_DNR(RDNA4ResourceStateEncoder)

- (instancetype)initWithCommandBuffer:(id)cb descriptor:(id)desc {
    (void)desc;
    self = [super initWithCommandBuffer:cb];
    if (!self) return nil;
    _cb = cb;
    _pendingOps = [NSMutableArray array];
    RDNA4LOGR("RDNA4ResourceStateEncoder %p", (__bridge void *)self);
    return self;
}

- (id)device { return [_cb device]; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)getType { return 4; }
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}

// Flush queued sparse mapping ops as one ordered command-buffer host action so preceding GPU
// segments complete before vkQueueBindSparse and following segments observe the new PTEs.
- (void)rdna4FlushPendingOps {
    if (!_pendingOps.count || [_cb rdna4Error]) {
        [_pendingOps removeAllObjects];
        return;
    }
    NSArray<RDNA4SparsePendingOp *> *batch = [_pendingOps copy];
    [_pendingOps removeAllObjects];
    NSError *queueErr = nil;
    if (![_cb rdna4EncodeOrderedHostAction:^BOOL(NSError **actionErr) {
        for (RDNA4SparsePendingOp *op in batch) {
            if (!op->indirect) {
                if (![op->tex rdna4ExecuteSparseMode:op->mode regions:op->regions
                                           mipLevels:op->mips slices:op->slices
                                               count:op->count error:actionErr])
                    return NO;
                continue;
            }
            rdna4sp_map_indirect_args rawArgs;
            memset(&rawArgs, 0, sizeof rawArgs);
            if ([op->indirectBuf contents]) {
                memcpy(&rawArgs, (const uint8_t *)[op->indirectBuf contents] + op->indirectOffset, sizeof rawArgs);
            } else {
                VkDeviceSize srcOff = 0;
                if (__builtin_add_overflow([op->indirectBuf rdna4VkOffset], (VkDeviceSize)op->indirectOffset, &srcOff)) {
                    if (actionErr) *actionErr = rdna4_err(150, @"sparse indirect buffer Vulkan offset overflow");
                    return NO;
                }
                RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:[op->indirectBuf device]
                                                                length:sizeof(rawArgs)
                                                               options:MTLResourceStorageModeShared
                                                                 error:actionErr];
                if (!stg || ![stg contents]) {
                    if (actionErr && !*actionErr)
                        *actionErr = rdna4_err(150, @"sparse indirect readback staging buffer allocation failed");
                    return NO;
                }
                BOOL unresolved = NO;
                BOOL copyOk = rdna4_oneshot(actionErr, ^(VkCommandBuffer cmd) {
                    VkBufferCopy bc = {
                        .srcOffset = srcOff,
                        .dstOffset = [stg rdna4VkOffset],
                        .size = sizeof(rawArgs),
                    };
                    vkCmdCopyBuffer(cmd, [op->indirectBuf vkBuffer], [stg vkBuffer], 1u, &bc);
                    VkMemoryBarrier mb = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                    };
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                         0u, 1u, &mb, 0u, NULL, 0u, NULL);
                }, &unresolved);
                if (!copyOk) {
                    if (unresolved) {
                        (void)CFBridgingRetain(stg);
                        (void)CFBridgingRetain(op->indirectBuf);
                    }
                    return NO;
                }
                memcpy(&rawArgs, [stg contents], sizeof rawArgs);
            }
            rdna4sp_region reg;
            uint64_t mip = 0u, slice = 0u;
            const char *why = NULL;
            int rc = rdna4sp_validate_indirect_args([op->tex rdna4SparseState], (uint32_t)op->mode,
                                                    &rawArgs, &reg, &mip, &slice, &why);
            if (rc != RDNA4SP_OK) {
                if (actionErr) *actionErr = rdna4_err(150, [NSString stringWithUTF8String:why ?: "invalid indirect sparse mapping arguments"]);
                return NO;
            }
            if (![op->tex rdna4ExecuteSparseMode:op->mode regions:&reg mipLevels:&mip slices:&slice count:1u error:actionErr])
                return NO;
        }
        return YES;
    } error:&queueErr]) {
        if (![_cb rdna4Error])
            [_cb rdna4Fail:queueErr.localizedDescription ?: @"failed to enqueue sparse bind action"];
    }
}

- (void)updateTextureMappings:(id<MTLTexture>)texture
                         mode:(MTLSparseTextureMappingMode)mode
                      regions:(const MTLRegion *)regions
                    mipLevels:(const NSUInteger *)mipLevels
                       slices:(const NSUInteger *)slices
                   numRegions:(NSUInteger)numRegions {
    if (_ended) { [_cb rdna4Fail:@"updateTextureMappings after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![texture isKindOfClass:[RDNA4SparseTexture class]] || [(RDNA4Texture *)texture device] != [_cb device] || ![texture isSparse]) {
        [_cb rdna4Fail:@"updateTextureMappings requires a sparse texture from this device"];
        return;
    }
    if (mode != MTLSparseTextureMappingModeMap && mode != MTLSparseTextureMappingModeUnmap) {
        [_cb rdna4Fail:@"updateTextureMappings: invalid MTLSparseTextureMappingMode"];
        return;
    }
    if (numRegions == 0u) return;
    if (numRegions > RDNA4SP_MAX_BATCH_REGIONS) {
        [_cb rdna4Fail:@"updateTextureMappings: numRegions exceeds maximum batch limit"];
        return;
    }
    if (!regions || !mipLevels || !slices) {
        [_cb rdna4Fail:@"updateTextureMappings: NULL regions, mipLevels, or slices pointer"];
        return;
    }

    RDNA4SparseTexture *stex = (RDNA4SparseTexture *)texture;
    RDNA4SparsePendingOp *op = [RDNA4SparsePendingOp new];
    op->tex = stex;
    op->mode = mode;
    op->count = (size_t)numRegions;
    op->regions = (rdna4sp_region *)malloc(op->count * sizeof(*op->regions));
    op->mips = (uint64_t *)malloc(op->count * sizeof(*op->mips));
    op->slices = (uint64_t *)malloc(op->count * sizeof(*op->slices));
    if (!op->regions || !op->mips || !op->slices) {
        [_cb rdna4Fail:@"updateTextureMappings: out of host memory"];
        return;
    }
    for (size_t i = 0; i < op->count; i++) {
        op->regions[i] = (rdna4sp_region){
            .origin = { (uint64_t)regions[i].origin.x, (uint64_t)regions[i].origin.y, (uint64_t)regions[i].origin.z },
            .size   = { (uint64_t)regions[i].size.width, (uint64_t)regions[i].size.height, (uint64_t)regions[i].size.depth },
        };
        op->mips[i] = (uint64_t)mipLevels[i];
        op->slices[i] = (uint64_t)slices[i];
    }

    NSError *valErr = nil;
    if (![stex rdna4ValidateRegions:op->regions mipLevels:op->mips slices:op->slices count:op->count mode:mode error:&valErr]) {
        [_cb rdna4Fail:valErr.localizedDescription ?: @"updateTextureMappings: region validation failed"];
        return;
    }
    [_cb rdna4RetainEncoded:stex];
    if ([stex heap]) [_cb rdna4RetainEncoded:[stex heap]];
    [_pendingOps addObject:op];
}

- (void)updateTextureMapping:(id<MTLTexture>)texture
                        mode:(MTLSparseTextureMappingMode)mode
                      region:(MTLRegion)region
                    mipLevel:(NSUInteger)mipLevel
                       slice:(NSUInteger)slice {
    [self updateTextureMappings:texture mode:mode regions:&region mipLevels:&mipLevel slices:&slice numRegions:1u];
}

- (void)updateTextureMapping:(id<MTLTexture>)texture
                        mode:(MTLSparseTextureMappingMode)mode
              indirectBuffer:(id<MTLBuffer>)indirectBuffer
        indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended) { [_cb rdna4Fail:@"updateTextureMapping(indirect) after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![texture isKindOfClass:[RDNA4SparseTexture class]] || [(RDNA4Texture *)texture device] != [_cb device] || ![texture isSparse]) {
        [_cb rdna4Fail:@"updateTextureMapping(indirect) requires a sparse texture from this device"];
        return;
    }
    if (mode != MTLSparseTextureMappingModeMap && mode != MTLSparseTextureMappingModeUnmap) {
        [_cb rdna4Fail:@"updateTextureMapping(indirect): invalid MTLSparseTextureMappingMode"];
        return;
    }
    if (![indirectBuffer isKindOfClass:[RDNA4Buffer class]] ||
        [(RDNA4Buffer *)indirectBuffer device] != [_cb device] ||
        [(RDNA4Buffer *)indirectBuffer isAliasable]) {
        [_cb rdna4Fail:@"updateTextureMapping(indirect) requires a non-aliasable RDNA4Buffer from this device"];
        return;
    }
    RDNA4Buffer *buf = (RDNA4Buffer *)indirectBuffer;
    if ((indirectBufferOffset & 3u) != 0u ||
        !rdna4_buffer_range([buf length], indirectBufferOffset, sizeof(rdna4sp_map_indirect_args))) {
        [_cb rdna4Fail:@"updateTextureMapping(indirect): indirectBufferOffset misaligned or out of bounds"];
        return;
    }
    RDNA4SparseTexture *stex = (RDNA4SparseTexture *)texture;
    RDNA4SparsePendingOp *op = [RDNA4SparsePendingOp new];
    op->tex = stex;
    op->mode = mode;
    op->indirect = YES;
    op->indirectBuf = buf;
    op->indirectOffset = indirectBufferOffset;
    [_cb rdna4RetainEncoded:stex];
    if ([stex heap]) [_cb rdna4RetainEncoded:[stex heap]];
    [_cb rdna4RetainEncoded:buf];
    [_pendingOps addObject:op];
}

- (void)updateFence:(id<MTLFence>)fence {
    if (_ended) { [_cb rdna4Fail:@"resourceState updateFence after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    [self rdna4FlushPendingOps];
    if ([_cb rdna4Error]) return;
    [_cb rdna4UpdateFence:fence];
}

- (void)waitForFence:(id<MTLFence>)fence {
    if (_ended) { [_cb rdna4Fail:@"resourceState waitForFence after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    [self rdna4FlushPendingOps];
    if ([_cb rdna4Error]) return;
    [_cb rdna4WaitForFence:fence];
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    [self rdna4FlushPendingOps];
    RDNA4LOGR("RDNA4ResourceStateEncoder endEncoding");
    [super endEncoding];
}
@end

GARNET_INTERNAL __attribute__((unused)) id rdna4_cb_new_resource_state_encoder(RDNA4CommandBuffer *cb, id desc) {
    if (!cb) return nil;
    RDNA4LOGR("cb resourceStateCommandEncoder");
    return [[RDNA4ResourceStateEncoder alloc] initWithCommandBuffer:cb descriptor:desc];
}

// ---------------------------------------------------------------------------------------------------------------
// MTLDevice sparse query & coordinate conversion helpers (called by GarnetDevice).
// Never opens RADV unexpectedly and NEVER claims MTLGPUFamilyApple6.
// ---------------------------------------------------------------------------------------------------------------
GARNET_INTERNAL __attribute__((unused)) NSUInteger rdna4_device_sparse_tile_size_in_bytes(void) {
    const rdna4dc_metal3_caps m3 = rdna4_metal3_caps();
    return (NSUInteger)rdna4sp_tile_size_in_bytes(&m3);
}

GARNET_INTERNAL __attribute__((unused)) NSUInteger rdna4_device_sparse_tile_size_for_page_size(NSInteger sparsePageSize) {
    const rdna4dc_metal3_caps m3 = rdna4_metal3_caps();
    return (NSUInteger)rdna4sp_tile_size_in_bytes_for_page_size(&m3, (int64_t)sparsePageSize);
}

GARNET_INTERNAL __attribute__((unused)) MTLSize rdna4_device_sparse_tile_size(MTLTextureType textureType,
                                                                     MTLPixelFormat pixelFormat,
                                                                     NSUInteger sampleCount) {
    const rdna4dc_metal3_caps m3 = rdna4_metal3_caps();
    rdna4sp_size sz = { 0u, 0u, 0u };
    if (!rdna4sp_tile_size_gated(&m3, (uint64_t)textureType, (uint64_t)pixelFormat,
                                 (uint64_t)sampleCount, &sz))
        return MTLSizeMake(0, 0, 0);

    const rdna4sp_fmt_info *fi = rdna4sp_fmt_lookup((uint64_t)pixelFormat);
    const RDNA4Fmt *fmt = rdna4_fmt(pixelFormat);
    if (!fmt) fmt = rdna4_fmt_ds(pixelFormat);
    if (!fmt || !fi) return MTLSizeMake(0, 0, 0);

    // Cross-check against RADV's authoritative sparse image granularity when RADV is open.
    // Never fall back to the static table if RADV reports zero matching sparse format properties.
    const rdna4_sparse_vk_fn_t *vk = rdna4_sparse_vk_fns();
    if (RDNA4R.ok && RDNA4R.pd && vk && vk->getPhysSparseImageFormatProps) {
        VkImageType vit = textureType == MTLTextureType3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        uint32_t propCount = 0u;
        vk->getPhysSparseImageFormatProps(RDNA4R.pd, fmt->vk, vit, (VkSampleCountFlagBits)sampleCount,
                                          usage, VK_IMAGE_TILING_OPTIMAL, &propCount, NULL);
        if (propCount == 0u) return MTLSizeMake(0, 0, 0);
        uint32_t cap = propCount > 8u ? 8u : propCount;
        VkSparseImageFormatProperties props[8];
        memset(props, 0, sizeof props);
        vk->getPhysSparseImageFormatProps(RDNA4R.pd, fmt->vk, vit, (VkSampleCountFlagBits)sampleCount,
                                          usage, VK_IMAGE_TILING_OPTIMAL, &cap, props);
        for (uint32_t i = 0u; i < cap; i++) {
            if ((props[i].aspectMask & fi->aspect_mask) == fi->aspect_mask &&
                props[i].imageGranularity.width && props[i].imageGranularity.height &&
                props[i].imageGranularity.depth) {
                return MTLSizeMake(props[i].imageGranularity.width,
                                   props[i].imageGranularity.height,
                                   props[i].imageGranularity.depth);
            }
        }
        return MTLSizeMake(0, 0, 0);
    }
    return MTLSizeMake((NSUInteger)sz.width, (NSUInteger)sz.height, (NSUInteger)sz.depth);
}

GARNET_INTERNAL __attribute__((unused)) MTLSize rdna4_device_sparse_tile_size_with_page_size(MTLTextureType textureType,
                                                                                    MTLPixelFormat pixelFormat,
                                                                                    NSUInteger sampleCount,
                                                                                    NSInteger sparsePageSize) {
    if (sparsePageSize != RDNA4SP_PAGE_SIZE_64) return MTLSizeMake(0, 0, 0);
    return rdna4_device_sparse_tile_size(textureType, pixelFormat, sampleCount);
}

GARNET_INTERNAL __attribute__((unused)) void rdna4_device_convert_sparse_pixel_regions(const MTLRegion *pixelRegions,
                                                                              MTLRegion *tileRegions,
                                                                              MTLSize tileSize,
                                                                              MTLSparseTextureRegionAlignmentMode mode,
                                                                              NSUInteger numRegions) {
    if (!numRegions || !pixelRegions || !tileRegions) return;
    rdna4sp_size ts = { (uint64_t)tileSize.width, (uint64_t)tileSize.height, (uint64_t)tileSize.depth };
    for (NSUInteger i = 0; i < numRegions; i++) {
        rdna4sp_region inR = {
            .origin = { (uint64_t)pixelRegions[i].origin.x, (uint64_t)pixelRegions[i].origin.y, (uint64_t)pixelRegions[i].origin.z },
            .size   = { (uint64_t)pixelRegions[i].size.width, (uint64_t)pixelRegions[i].size.height, (uint64_t)pixelRegions[i].size.depth },
        };
        rdna4sp_region outR = { {0, 0, 0}, {0, 0, 0} };
        if (rdna4sp_convert_pixel_regions_to_tiles(&inR, &outR, ts, (uint32_t)mode, 1u)) {
            tileRegions[i] = MTLRegionMake3D((NSUInteger)outR.origin.x, (NSUInteger)outR.origin.y, (NSUInteger)outR.origin.z,
                                             (NSUInteger)outR.size.width, (NSUInteger)outR.size.height, (NSUInteger)outR.size.depth);
        } else {
            tileRegions[i] = MTLRegionMake3D(0, 0, 0, 0, 0, 0);
        }
    }
}

GARNET_INTERNAL __attribute__((unused)) void rdna4_device_convert_sparse_tile_regions(const MTLRegion *tileRegions,
                                                                             MTLRegion *pixelRegions,
                                                                             MTLSize tileSize,
                                                                             NSUInteger numRegions) {
    if (!numRegions || !tileRegions || !pixelRegions) return;
    rdna4sp_size ts = { (uint64_t)tileSize.width, (uint64_t)tileSize.height, (uint64_t)tileSize.depth };
    for (NSUInteger i = 0; i < numRegions; i++) {
        rdna4sp_region inR = {
            .origin = { (uint64_t)tileRegions[i].origin.x, (uint64_t)tileRegions[i].origin.y, (uint64_t)tileRegions[i].origin.z },
            .size   = { (uint64_t)tileRegions[i].size.width, (uint64_t)tileRegions[i].size.height, (uint64_t)tileRegions[i].size.depth },
        };
        rdna4sp_region outR = { {0, 0, 0}, {0, 0, 0} };
        if (rdna4sp_convert_tile_regions_to_pixels(&inR, &outR, ts, 1u)) {
            pixelRegions[i] = MTLRegionMake3D((NSUInteger)outR.origin.x, (NSUInteger)outR.origin.y, (NSUInteger)outR.origin.z,
                                              (NSUInteger)outR.size.width, (NSUInteger)outR.size.height, (NSUInteger)outR.size.depth);
        } else {
            pixelRegions[i] = MTLRegionMake3D(0, 0, 0, 0, 0, 0);
        }
    }
}

#endif /* RDNA4_SPARSE_IMPL_INC */
