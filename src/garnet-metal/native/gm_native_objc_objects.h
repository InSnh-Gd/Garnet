/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_objects.h - Internal (hidden-visibility) Objective-C++ Metal
 * compute, buffer, library, function, pipeline, queue, command-buffer, compute
 * encoder, and blit encoder objects backed by NativeComputeRunner & NativeMetal-AMD.
 *
 * None of these classes are exported from GarnetMetal.bundle; only GarnetDevice
 * (gm_native_objc_shell.{h,mm}) carries default visibility.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_ai_wmma.h"
#include "gm_native_compute_runner.h"
#include "gm_native_gfx_runner.h"
#include "gm_native_iosurface.h"
#include "gm_native_mem.h"
#include "gm_native_mtl_apps_state.h"
#include "gm_native_mtl_state.h"
#include "gm_native_surface.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

#define GM_NATIVE_METAL_ERROR_DOMAIN_INTERNAL @"org.garnet.metal.native"

namespace gm::native::mtl {

struct GarnetDeviceCore {
    std::unique_ptr<gm::native::NativeComputeRunner> runner;
    std::mutex runnerMutex;
    std::unique_ptr<gm::native::NativeGfxRunner> gfxRunner;
    std::mutex gfxMutex;
    gm::native::NativeSurfaceContext surfaceCtx;
    bool surfaceCtxReady = false;
    gm::native::NativeIoAccelNegCache ioAccelNegCache;
    std::atomic<uint64_t> unsupportedCalls{0ull};
    std::atomic<uint64_t> nextDrawableID{1ull};
    gm::native::BarClassification barInfo = {};
    uint64_t maxWorkingSetBytes = 0ull;
};

/* Caller holds core.gfxMutex. Lazily initializes NativeGfxRunner on first render use. */
bool ensure_gfx_runner(GarnetDeviceCore &core, std::string &out_error);

NSError *make_native_objc_error(NSInteger code, NSString *detail);

} // namespace gm::native::mtl

@class GarnetDevice;
@class GarnetNativeBuffer;
@class GarnetNativeFunction;
@class GarnetNativeLibrary;
@class GarnetNativeComputePipelineState;
@class GarnetNativeCommandQueue;
@class GarnetNativeCommandBuffer;
@class GarnetNativeComputeCommandEncoder;
@class GarnetNativeBlitCommandEncoder;

__attribute__((visibility("hidden")))
@interface GarnetNativeBuffer : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) NSUInteger length;
@property (nonatomic, readonly, nullable) void *contents;
@property (nonatomic, readonly) uint64_t gpuAddress;
@property (nonatomic, readonly) MTLStorageMode storageMode;
@property (nonatomic, readonly) MTLCPUCacheMode cpuCacheMode;
@property (nonatomic, readonly) MTLResourceOptions resourceOptions;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                               length:(NSUInteger)length
                                bytes:(nullable const void *)bytes
                              options:(MTLResourceOptions)options
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                          bytesNoCopy:(void *)pointer
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                          deallocator:(void (^ _Nullable)(void *pointer, NSUInteger length))deallocator
                                error:(NSError * _Nullable * _Nullable)error;

- (void)didModifyRange:(NSRange)range;
- (uint64_t)gmBaseGpuVA;
- (BOOL)gmIsPrivate;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeFunction : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly) MTLFunctionType functionType;
@property (nonatomic, copy, nullable) NSString *label;

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                        name:(NSString *)name
                   entryName:(NSString *)entryName
                functionType:(MTLFunctionType)functionType
                 bitcodeData:(NSData *)bitcodeData
                 reqdWGSize0:(uint32_t)wg0
                 reqdWGSize1:(uint32_t)wg1
                 reqdWGSize2:(uint32_t)wg2
        maxTotalThreadsPerTG:(uint32_t)maxTG
          requiresSimdgroup32:(BOOL)reqSimd32;

- (NSData *)gmBitcodeData;
- (NSString *)gmEntryName;
- (void)gmCopyReqdWGSize:(uint32_t *)outWG;
- (uint32_t)gmMaxTotalThreadsPerTG;
- (BOOL)gmRequiresSimdgroup32;
- (void)gmSetFuncConstants:(const std::vector<gm::native::NativeFuncConstBinding> &)fcs
                      hash:(uint64_t)fcHash;
- (const std::vector<gm::native::NativeFuncConstBinding> &)gmFuncConstants;
- (uint64_t)gmFuncConstantsHash;
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeLibrary : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy) NSArray<NSString *> *functionNames;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 data:(NSData *)data
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable id)newFunctionWithName:(NSString *)functionName;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeComputePipelineState : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, nullable, copy) NSString *label;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property (nonatomic, readonly) NSUInteger threadExecutionWidth;
@property (nonatomic, readonly) NSUInteger staticThreadgroupMemoryLength;
@property (nonatomic, readonly) BOOL supportIndirectCommandBuffers;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                                error:(NSError * _Nullable * _Nullable)error;

- (BOOL)gmGetKernelForLocalSize:(const uint32_t *)localSize
                        partial:(BOOL)partial
                      outKernel:(gm::native::NativeCompiledKernel &)outKernel
                          error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmGetMlxWmmaKernelWithDesc:(const gm::native::NativeMlxWmmaCompileDesc &)desc
                         outKernel:(gm::native::NativeCompiledKernel &)outKernel
                             error:(NSError * _Nullable * _Nullable)error;
- (GarnetNativeFunction *)gmFunction;
- (BOOL)gmMatchesMlxWmma:(gm::native::NativeWmmaKernelMatch &)outMatch;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeCommandQueue : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
        maxCommandBufferCount:(NSUInteger)maxCount;

- (nullable id)commandBuffer;
- (nullable id)commandBufferWithUnretainedReferences;
- (dispatch_queue_t)gmExecQueue;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeCommandBuffer : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, nullable, weak) GarnetNativeCommandQueue *commandQueue;
@property (nonatomic, readonly) MTLCommandBufferStatus status;
@property (nonatomic, readonly, nullable) NSError *error;
@property (nonatomic, copy, nullable) NSString *label;

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                       queue:(GarnetNativeCommandQueue *)queue;

- (nullable id)computeCommandEncoder;
- (nullable id)blitCommandEncoder;
- (nullable id)renderCommandEncoderWithDescriptor:(id)descriptor;
- (void)presentDrawable:(id)drawable;
- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime;
- (void)enqueue;
- (void)commit;
- (void)waitUntilCompleted;
- (void)addCompletedHandler:(void (^)(id commandBuffer))block;

/* Internal hooks for modular render/texture/drawable encoders (hidden). */
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore;
- (void)gmRecordEncodeError:(NSError *)error;
- (void)gmAppendExternalBatch:(NSError * _Nullable (^)(void))block;
- (void)gmAppendPendingDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime;
- (BOOL)gmAllocateTransientBytes:(const void *)bytes
                          length:(uint64_t)length
                        outGpuVA:(uint64_t &)outVA
                           error:(NSError * _Nullable * _Nullable)error;
- (void)gmEndActiveEncoder:(id)encoder;
- (void)gmAppendPrebuiltKernelDispatch:(const gm::native::NativeCompiledKernel &)kernel
                                 local:(const uint32_t *)local
                                groups:(const uint32_t *)groups
                             bufferVAs:(const std::vector<uint64_t> &)bufferVAs
                           bindingRefs:(const std::vector<gm::native::mtl::BindingRef> &)refs
                       retainedBuffers:(const std::vector<GarnetNativeBuffer *> &)retained
                              usedWmma:(BOOL)usedWmma;
- (uint32_t)gmWmmaDispatchCount;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeComputeCommandEncoder : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (void)setComputePipelineState:(id)pipelineState;
- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)endEncoding;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeBlitCommandEncoder : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size;
- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin;
- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value;
- (void)endEncoding;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_OBJECTS_H */
