// garnet_sparse_internal.h - Shared internal declarations for sparse/PRT heaps, textures, and resource-state encoding.
#ifndef GARNET_SPARSE_INTERNAL_H
#define GARNET_SPARSE_INTERNAL_H

#include "garnet_commands_internal.h"
#include "garnet_sparse.h"
#include "garnet_mtl4_pure.h"

@interface RDNA4SparseHeap : _MTLHeap
@end

@interface RDNA4SparseTexture : RDNA4Texture
- (BOOL)rdna4ValidateRegions:(const rdna4sp_region *)regions mipLevels:(const uint64_t *)mips
                      slices:(const uint64_t *)slices count:(size_t)count
                        mode:(MTLSparseTextureMappingMode)mode error:(NSError **)err;
- (BOOL)rdna4ExecuteSparseMode:(MTLSparseTextureMappingMode)mode
                       regions:(const rdna4sp_region *)regions
                     mipLevels:(const uint64_t *)mips
                        slices:(const uint64_t *)slices
                         count:(size_t)count
                         error:(NSError **)err;
- (BOOL)rdna4ExecutePlacementTextureUpdate:(MTLSparseTextureMappingMode)mode
                                    region:(rdna4sp_region)region
                                  mipLevel:(uint64_t)mipLevel
                                     slice:(uint64_t)slice
                                      heap:(id)heap
                                heapOffset:(uint64_t)heapOffset
                                     error:(NSError **)err;
- (BOOL)rdna4CopySparseMappingsFrom:(RDNA4SparseTexture *)source
                         srcRegions:(const rdna4sp_region *)srcRegions
                          srcLevels:(const uint64_t *)srcLevels
                          srcSlices:(const uint64_t *)srcSlices
                         dstOrigins:(const rdna4sp_origin *)dstOrigins
                          dstLevels:(const uint64_t *)dstLevels
                          dstSlices:(const uint64_t *)dstSlices
                              count:(size_t)count
                              error:(NSError **)err;
@end

@interface RDNA4SparseBuffer : RDNA4Buffer
- (instancetype)initSparseWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                      sparsePageSize:(NSInteger)sparsePageSize error:(NSError **)err;
- (NSUInteger)rdna4SparsePageMultiplier;
- (BOOL)rdna4ValidateSparseUpdateMode:(MTLSparseTextureMappingMode)mode
                                range:(NSRange)tileRange
                                 heap:(id)heap
                           heapOffset:(NSUInteger)heapOffset
                                error:(NSError **)err;
- (BOOL)rdna4UpdateSparseRange:(NSRange)tileRange
                          mode:(MTLSparseTextureMappingMode)mode
                          heap:(id)heap
                    heapOffset:(NSUInteger)heapOffset
                         error:(NSError **)err;
- (BOOL)rdna4ValidateSparseCopyFrom:(RDNA4SparseBuffer *)source
                        sourceRange:(NSRange)sourceRange
                  destinationOffset:(NSUInteger)dstOffset
                              error:(NSError **)err;
- (BOOL)rdna4CopySparseRange:(NSRange)sourceRange
                  fromBuffer:(RDNA4SparseBuffer *)source
                    toOffset:(NSUInteger)dstOffset
                       error:(NSError **)err;
@end

@interface RDNA4ResourceStateEncoder : _MTLCommandEncoder
@end

GARNET_INTERNAL_EXTERN BOOL rdna4_sparse_heap_valid_for_device(id heap, id device, uint64_t *total64kPagesOut);
GARNET_INTERNAL_EXTERN id rdna4_sparse_buffer_new(id dev, NSUInteger len, MTLResourceOptions opts,
                                                  NSInteger sparsePageSize, NSError **err);
GARNET_INTERNAL_EXTERN id rdna4_sparse_heap_new(id dev, MTLHeapDescriptor *d, NSError **err);
GARNET_INTERNAL_EXTERN id rdna4_cb_new_resource_state_encoder(RDNA4CommandBuffer *cb, id desc);
GARNET_INTERNAL_EXTERN NSUInteger rdna4_device_sparse_tile_size_in_bytes(void);
GARNET_INTERNAL_EXTERN NSUInteger rdna4_device_sparse_tile_size_for_page_size(NSInteger sparsePageSize);
GARNET_INTERNAL_EXTERN MTLSize rdna4_device_sparse_tile_size(MTLTextureType textureType,
                                                                     MTLPixelFormat pixelFormat,
                                                                     NSUInteger sampleCount);
GARNET_INTERNAL_EXTERN MTLSize rdna4_device_sparse_tile_size_with_page_size(MTLTextureType textureType,
                                                                                    MTLPixelFormat pixelFormat,
                                                                                    NSUInteger sampleCount,
                                                                                    NSInteger sparsePageSize);
GARNET_INTERNAL_EXTERN void rdna4_device_convert_sparse_pixel_regions(const MTLRegion *pixelRegions,
                                                                              MTLRegion *tileRegions,
                                                                              MTLSize tileSize,
                                                                              MTLSparseTextureRegionAlignmentMode mode,
                                                                              NSUInteger numRegions);
GARNET_INTERNAL_EXTERN void rdna4_device_convert_sparse_tile_regions(const MTLRegion *tileRegions,
                                                                             MTLRegion *pixelRegions,
                                                                             MTLSize tileSize,
                                                                             NSUInteger numRegions);

#endif /* GARNET_SPARSE_INTERNAL_H */
