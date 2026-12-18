/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_shell.h - Minimal pure-native Objective-C++ GarnetMetal.bundle
 * entrypoint facade backed directly by src/garnet-metal/native/ and
 * NativeMetal-AMD (AIR -> NIR -> ACO -> GFX12 UMQ).
 *
 * Only _OBJC_CLASS_$_GarnetDevice and _OBJC_METACLASS_$_GarnetDevice are
 * exported by the bundle; all C++ / Mesa / NativeMetal-AMD symbols remain hidden.
 * Any unimplemented Metal selector fails closed (returns nil / NO with an
 * NSError tagged UNSUPPORTED) and increments unsupported-selector telemetry.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SHELL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SHELL_H

#import <Foundation/Foundation.h>
#include <stdint.h>

NS_ASSUME_NONNULL_BEGIN

#define GM_NATIVE_METAL_ERROR_DOMAIN @"org.garnet.metal.native"

typedef NS_ENUM(NSInteger, GMNativeMetalErrorCode) {
    GMNativeMetalErrorUnsupported     = 1,
    GMNativeMetalErrorInitFailed      = 2,
    GMNativeMetalErrorCompileFailed   = 3,
    GMNativeMetalErrorDispatchFailed  = 4,
    GMNativeMetalErrorInvalidArgument = 5,
};

__attribute__((visibility("default")))
@interface GarnetDevice : NSObject

/* MTLCopyAllDevices-compatible probe entrypoint for pure-native GarnetMetal. */
+ (NSArray<GarnetDevice *> *)copyAllDevices;

/* Initialize and return the default live RX 9000 / GFX12 device, or nil on error. */
+ (nullable GarnetDevice *)createDefaultDeviceWithError:(NSError * _Nullable * _Nullable)error;

/* GarnetNativeMetalProbe-style diagnostic snapshot of bundle + live GPU state. */
+ (NSDictionary<NSString *, id> *)probeInfoWithError:(NSError * _Nullable * _Nullable)error;

@property (nonatomic, readonly, getter=isReady) BOOL ready;
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly) uint64_t registryID;
@property (nonatomic, readonly, getter=isLowPower) BOOL lowPower;
@property (nonatomic, readonly, getter=isHeadless) BOOL headless;
@property (nonatomic, readonly, getter=isRemovable) BOOL removable;
@property (nonatomic, readonly) BOOL hasUnifiedMemory;
@property (nonatomic, readonly) uint64_t recommendedMaxWorkingSetSize;
@property (nonatomic, readonly) uint64_t unsupportedSelectorCalls;

/* Detailed pure-native device, BAR, subsystem, and telemetry snapshot. */
- (NSDictionary<NSString *, id> *)deviceInfoDictionary;

/*
 * Compile a real LLVM/AIR compute kernel bitcode buffer through NativeMetal-AMD
 * (bitcode -> AIR metadata -> NIR -> ACO -> GFX12 ISA) and execute a 64-element
 * float vector-add dispatch directly on live Garnet.kext UMQ.
 */
- (BOOL)runAirVecAddSmokeWithBitcode:(NSData *)bitcode
                           entryName:(NSString *)entryName
                          outDetails:(NSDictionary<NSString *, id> * _Nullable * _Nullable)outDetails
                               error:(NSError * _Nullable * _Nullable)error;

- (BOOL)runAirVecAddSmokeWithBitcode:(NSData *)bitcode
                           entryName:(NSString *)entryName
                               error:(NSError * _Nullable * _Nullable)error;

/*
 * Fail-closed unimplemented Metal factory selectors. Each increments
 * unsupportedSelectorCalls telemetry and returns nil (with UNSUPPORTED NSError
 * when an error out-pointer is provided). Never returns fake-success objects.
 */
- (nullable id)newCommandQueue;
- (nullable id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount;
- (nullable id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options;
- (nullable id)newTextureWithDescriptor:(id)descriptor;
- (nullable id)newHeapWithDescriptor:(id)descriptor;
- (nullable id)newEvent;
- (nullable id)newSharedEvent;
- (nullable id)newIndirectCommandBufferWithDescriptor:(id)descriptor
                                      maxCommandCount:(NSUInteger)maxCount
                                              options:(NSUInteger)options;
- (nullable id)newAccelerationStructureWithDescriptor:(id)descriptor;
- (nullable id)newLibraryWithSource:(NSString *)source
                            options:(nullable id)options
                              error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newLibraryWithData:(dispatch_data_t)data
                            error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newComputePipelineStateWithFunction:(id)computeFunction
                                             error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                                              error:(NSError * _Nullable * _Nullable)error;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SHELL_H */
