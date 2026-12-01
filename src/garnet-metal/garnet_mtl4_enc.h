#pragma once

#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <Metal/MTL4RenderCommandEncoder.h>
#include "garnet_mtl4_pure.h"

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
    MTL4RenderPassDescriptor *descriptor) API_AVAILABLE(macos(26.0));
GARNET_INTERNAL_EXTERN RDNA4Buffer * _Nullable rdna4_mtl4_lookup_tensor(id device, uint64_t resource);

NS_ASSUME_NONNULL_END
