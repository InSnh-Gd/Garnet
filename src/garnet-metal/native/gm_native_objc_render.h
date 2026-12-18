/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render.h - Hidden-visibility Objective-C++
 * MTLRenderPipelineState and MTLRenderCommandEncoder backed by
 * NativeMetal-AMD (AIR -> NIR -> ACO GFX12) and NativeGfxRunner direct PM4.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_gfx_runner.h"
#include "gm_native_mtl_gfx_state.h"
#include "gm_native_objc_objects.h"
#include "gm_native_objc_texture.h"

#include <cstdint>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

@class GarnetNativeRenderPipelineState;
@class GarnetNativeRenderCommandEncoder;

__attribute__((visibility("hidden")))
@interface GarnetNativeRenderPipelineState : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy, nullable) NSString *label;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property (nonatomic, readonly) NSUInteger threadExecutionWidth;
@property (nonatomic, readonly) BOOL supportIndirectCommandBuffers;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (const gm_native_gfx_pipeline_state_t &)gmGfxPipelineState;
- (const gm_native_gfx_pso_pm4_chunk_t &)gmBakedPipelinePm4;
- (const gm_native_gfx_blend_state_t &)gmBlendForAttachment:(NSUInteger)index;
- (BOOL)gmHasFragmentStage;
- (BOOL)gmVsUsesStageTable;
- (BOOL)gmFsUsesStageTable;
- (uint8_t)gmVsInlineCount;
- (uint8_t)gmVsInlineSlot:(uint8_t)i;
- (uint8_t)gmFsInlineCount;
- (uint8_t)gmFsInlineSlot:(uint8_t)i;
- (uint32_t)gmVsNumVgprs;
- (uint32_t)gmFsNumVgprs;
- (uint32_t)gmVsLdsBytes;
- (uint32_t)gmSampleCount;
- (BOOL)gmAlphaToCoverage;
- (BOOL)gmAlphaToOne;
- (BOOL)gmFsUsesDiscard;
- (BOOL)gmFsWritesDepth;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeRenderCommandEncoder : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                                        device:(GarnetDevice *)device
                                    descriptor:(id)descriptor
                                         error:(NSError * _Nullable * _Nullable)error;

- (void)setRenderPipelineState:(id)pipelineState;
- (void)setViewport:(MTLViewport)viewport;
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count;
- (void)setScissorRect:(MTLScissorRect)rect;
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count;
- (void)setCullMode:(MTLCullMode)cullMode;
- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding;
- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode;
- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode;
- (void)setDepthStencilState:(nullable id)depthStencilState;
- (void)setStencilReferenceValue:(uint32_t)referenceValue;
- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue;
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha;

- (void)setVertexBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setVertexTexture:(nullable id)texture atIndex:(NSUInteger)index;
- (void)setVertexSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;

- (void)setFragmentBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setFragmentTexture:(nullable id)texture atIndex:(NSUInteger)index;
- (void)setFragmentSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount;
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount;
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance;

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance;

- (void)updateFence:(id)fence afterStages:(MTLRenderStages)stages;
- (void)waitForFence:(id)fence beforeStages:(MTLRenderStages)stages;
- (void)endEncoding;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_H */
