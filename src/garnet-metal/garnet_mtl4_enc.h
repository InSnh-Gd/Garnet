#pragma once

#import "garnet_metal_internal.h"
#import "garnet_commands_internal.h"
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <Metal/MTL4RenderCommandEncoder.h>
#import <Metal/MTLTensor.h>
#include "garnet_mtl4_pure.h"
#include "garnet_tensor_pure.h"
#include "garnet_mtl4_ml_pure.h"

NS_ASSUME_NONNULL_BEGIN

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4ArgumentTable : NSObject <MTL4ArgumentTable>
@property (readonly) id<MTLDevice> device;
@property (readonly, nonatomic, nullable) NSString *label;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(nullable MTL4ArgumentTableDescriptor *)descriptor
                                  error:(NSError * _Nullable * _Nullable)error;
- (rdna4mtl4_arguments)rdna4Snapshot;
@end

API_AVAILABLE(macos(26.0))
@protocol RDNA4MTL4EncoderOwner <MTL4CommandBuffer>
- (void)rdna4EncoderEnded:(id<MTL4CommandEncoder>)encoder;
- (nullable RDNA4CommandBuffer *)rdna4ActiveFXRecording;
@end

GARNET_INTERNAL_EXTERN id<MTL4ComputeCommandEncoder> _Nullable rdna4_mtl4_compute_encoder(
    id<RDNA4MTL4EncoderOwner> owner, RDNA4CommandBuffer *recording) API_AVAILABLE(macos(26.0));
GARNET_INTERNAL_EXTERN id<MTL4RenderCommandEncoder> _Nullable rdna4_mtl4_render_encoder(
    id<RDNA4MTL4EncoderOwner> owner, RDNA4CommandBuffer *recording,
    MTL4RenderPassDescriptor *descriptor, MTL4RenderEncoderOptions options) API_AVAILABLE(macos(26.0));
GARNET_INTERNAL_EXTERN RDNA4Buffer * _Nullable rdna4_mtl4_lookup_tensor(id device, uint64_t resource);
GARNET_INTERNAL_EXTERN BOOL rdna4_mtl4_lookup_tensor_ml_info(
    id device, uint64_t resource,
    RDNA4Buffer * _Nullable * _Nonnull backingOut,
    garnet_mtl4_ml_tensor_info_t * _Nonnull infoOut) API_AVAILABLE(macos(26.0));
GARNET_INTERNAL_EXTERN BOOL rdna4_mtl4_tensor_copy_info(
    id<MTLTensor> tensor, id<MTLDevice> device,
    RDNA4Buffer * _Nullable * _Nonnull backingOut, NSUInteger *offsetOut,
    size_t *rankOut, unsigned *elemBitsOut,
    int64_t *extentsOut, rdna4_tensor_layout *layoutOut) API_AVAILABLE(macos(26.0));

NS_ASSUME_NONNULL_END
