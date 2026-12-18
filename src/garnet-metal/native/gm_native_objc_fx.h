/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_fx.h - Internal (hidden-visibility) pure-native MetalFX
 * FSR 3.1.6 bridge (MTLFXTemporalScaler, MTLFXFrameInterpolator) backed by
 * gm_native_fx_runner.*, gm_native_fsr3_layout.*, and verified zero-SPIR-V
 * fsr3_gfx12.gmnirb1 serialized-NIR bundle.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_H

#import "gm_native_objc_objects.h"
#import "gm_native_objc_shell.h"

#include "gm_native_fsr3_layout.h"
#include "gm_native_fx_runner.h"

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeFXTemporalScaler : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) NSUInteger inputWidth;
@property (nonatomic, readonly) NSUInteger inputHeight;
@property (nonatomic, readonly) NSUInteger outputWidth;
@property (nonatomic, readonly) NSUInteger outputHeight;
@property (nonatomic, readonly) MTLPixelFormat colorTextureFormat;
@property (nonatomic, readonly) MTLPixelFormat depthTextureFormat;
@property (nonatomic, readonly) MTLPixelFormat motionTextureFormat;
@property (nonatomic, readonly) MTLPixelFormat outputTextureFormat;

@property (nonatomic, strong, nullable) id colorTexture;
@property (nonatomic, strong, nullable) id depthTexture;
@property (nonatomic, strong, nullable) id motionTexture;
@property (nonatomic, strong, nullable) id reactiveMaskTexture;
@property (nonatomic, strong, nullable) id outputTexture;
@property (nonatomic, strong, nullable) id fence;

@property (nonatomic) float jitterOffsetX;
@property (nonatomic) float jitterOffsetY;
@property (nonatomic) float motionVectorScaleX;
@property (nonatomic) float motionVectorScaleY;
@property (nonatomic) BOOL depthReversed;
@property (nonatomic) BOOL reset;

- (void)encodeToCommandBuffer:(id)commandBuffer;

/* Honest diagnostic accessors verifying real GMNIRB1 FSR 3.1.6 execution. */
- (NSUInteger)gmLoadedBundleEntries;
- (NSString *)gmPlannedEntryName;
- (uint32_t)gmDispatchedPassCount;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeFXFrameInterpolator : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) NSUInteger inputWidth;
@property (nonatomic, readonly) NSUInteger inputHeight;
@property (nonatomic, readonly) NSUInteger outputWidth;
@property (nonatomic, readonly) NSUInteger outputHeight;
@property (nonatomic, readonly) MTLPixelFormat colorTextureFormat;
@property (nonatomic, readonly) MTLPixelFormat depthTextureFormat;
@property (nonatomic, readonly) MTLPixelFormat motionTextureFormat;
@property (nonatomic, readonly) MTLPixelFormat outputTextureFormat;

@property (nonatomic, strong, nullable) id prevColorTexture;
@property (nonatomic, strong, nullable) id colorTexture;
@property (nonatomic, strong, nullable) id depthTexture;
@property (nonatomic, strong, nullable) id motionTexture;
@property (nonatomic, strong, nullable) id outputTexture;
@property (nonatomic, strong, nullable) id fence;

@property (nonatomic) float jitterOffsetX;
@property (nonatomic) float jitterOffsetY;
@property (nonatomic) float motionVectorScaleX;
@property (nonatomic) float motionVectorScaleY;
@property (nonatomic) BOOL depthReversed;
@property (nonatomic) BOOL shouldResetHistory;
@property (nonatomic) float deltaTime;
@property (nonatomic) float nearPlane;
@property (nonatomic) float farPlane;
@property (nonatomic) float fieldOfView;
@property (nonatomic) float aspectRatio;

- (void)encodeToCommandBuffer:(id)commandBuffer;

- (NSUInteger)gmLoadedBundleEntries;
- (NSString *)gmPlannedEntryName;
- (uint32_t)gmDispatchedPassCount;

@end

@interface GarnetDevice (GarnetM5Fx)
- (BOOL)supportsMetalFXTemporalScaler;
- (BOOL)supportsMetalFXFrameInterpolator;
- (nullable id)newTemporalScalerWithDescriptor:(id)descriptor;
- (nullable id)newFrameInterpolatorWithDescriptor:(id)descriptor;
@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_H */
