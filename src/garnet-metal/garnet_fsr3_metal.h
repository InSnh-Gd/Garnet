#ifndef GARNET_FSR3_METAL_H
#define GARNET_FSR3_METAL_H

#include "../garnet-fx/garnet_fsr3_effect.h"

@class RDNA4CommandBuffer;

@interface GarnetFSR3Context : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device config:(garnet_fsr3_effect_config)config
                     descriptor:(garnet_fx_effect_desc_t)descriptor interpolation:(BOOL)interpolation;
- (VkResult)encode:(RDNA4CommandBuffer *)commandBuffer bindings:(const GarnetFXImageBinding *)bindings
             fence:(id<MTLFence>)fence frame:(garnet_fsr3_frame)frame reversedDepth:(BOOL)reversedDepth preExposure:(float)preExposure;
@end

GARNET_INTERNAL_EXTERN BOOL garnet_fx_available(BOOL interpolation);

#endif
