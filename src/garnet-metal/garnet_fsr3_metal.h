#ifndef GARNET_FSR3_METAL_H
#define GARNET_FSR3_METAL_H

#include "../garnet-fx/garnet_fsr3_effect.h"
#include "../garnet-fx/garnet_fx_config_pure.h"

@class RDNA4CommandBuffer;
@class RDNA4Texture;

@interface RDNA4Texture (GarnetFXImageBridge)
- (BOOL)rdna4FXImage:(garnet_fx_image_t *)image writable:(BOOL)writable;
@end

typedef struct {
    __unsafe_unretained id<MTLTexture> texture;
    VkFormat formatOverride;
} GarnetFXImageBinding;

typedef struct {
    uint64_t frame_id;
    uint32_t dispatch_flags;
    float view_to_clip[16];
    float world_to_view[16];
    float aspect_ratio;
    float view_space_to_meters;
    float sharpness;
    VkBool32 enable_sharpening;
    VkRect2D interpolation_rect;
} GarnetFXFrameExtra;

typedef enum {
    GarnetFXEffectTemporalUpscaler = 0,
    GarnetFXEffectFrameInterpolator = 1,
    GarnetFXEffectTemporalDenoisedScaler = 2,
} GarnetFXEffectKind;

@interface GarnetFSR3Context : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device config:(garnet_fsr3_effect_config)config
                     descriptor:(garnet_fx_effect_desc_t)descriptor kind:(GarnetFXEffectKind)kind
            pairedScalerContext:(GarnetFSR3Context *)pairedScalerContext;
- (void *)rdna4ProvidedEffectForProvider:(const garnet_fx_provider_t **)providerOut;
- (VkResult)encode:(RDNA4CommandBuffer *)commandBuffer bindings:(const GarnetFXImageBinding *)bindings
             count:(NSUInteger)count fence:(id<MTLFence>)fence frame:(garnet_fsr3_frame)frame
             extra:(const GarnetFXFrameExtra *)extra reversedDepth:(BOOL)reversedDepth
       preExposure:(float)preExposure;
@end

GARNET_INTERNAL_EXTERN garnet_fx_resolved_config_t garnet_fx_process_config(void);
GARNET_INTERNAL_EXTERN BOOL garnet_fx_available(BOOL interpolation);
GARNET_INTERNAL_EXTERN BOOL garnet_fx_denoised_available(void);

@interface RDNA4CommandBuffer (GarnetFXEncode)
- (VkResult)rdna4EncodeFX:(const GarnetFXImageBinding *)bindings
                    count:(NSUInteger)count
                    fence:(id<MTLFence>)fence
                  history:(RDNA4Fence *)history
                    owner:(id)owner
                   record:(VkResult (^)(VkCommandBuffer, const garnet_fx_image_t *, garnet_fx_submission_t *))record;
@end

#endif
