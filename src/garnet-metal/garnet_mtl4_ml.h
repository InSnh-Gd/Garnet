#pragma once

#if __has_include(<Metal/MTL4MachineLearningPipeline.h>) && \
    __has_include(<Metal/MTL4MachineLearningCommandEncoder.h>) && \
    __has_include(<Metal/MTL4ArgumentTable.h>) && \
    __has_include(<Metal/MTL4Compiler.h>)

#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4MachineLearningCommandEncoder.h>
#import <Metal/MTL4MachineLearningPipeline.h>
#include "garnet_mtl4_enc.h"
#include "garnet_mtl4_ml_pure.h"

NS_ASSUME_NONNULL_BEGIN

// Inspect and validate a .mtlpackage bundle loaded via -[GarnetDevice newLibraryWithURL:error:].
// Sets *handledOut = YES when url targets a .mtlpackage or directory bundle (either returning a
// validated library or failing closed with *error); sets *handledOut = NO for normal .metallib files.
GARNET_INTERNAL_EXTERN id<MTLLibrary> _Nullable rdna4_mtl4_ml_load_library_url(
    id<MTLDevice> device,
    NSURL *url,
    id<MTLLibrary> _Nullable (^superLoader)(NSError * _Nullable * _Nullable),
    BOOL *handledOut,
    NSError * _Nullable * _Nullable error) API_AVAILABLE(macos(26.0));

// Compile an MTL4MachineLearningPipelineState backed by runtime-loaded MPSGraphExecutable.
GARNET_INTERNAL_EXTERN id<MTL4MachineLearningPipelineState> _Nullable rdna4_mtl4_ml_pipeline_new(
    id<MTLDevice> device,
    MTL4MachineLearningPipelineDescriptor * _Nullable descriptor,
    NSError * _Nullable * _Nullable error) API_AVAILABLE(macos(26.0));

// Create an MTL4MachineLearningCommandEncoder bound to an active Metal 4 GFX recording.
GARNET_INTERNAL_EXTERN id<MTL4MachineLearningCommandEncoder> _Nullable rdna4_mtl4_ml_encoder(
    id<RDNA4MTL4EncoderOwner> owner,
    RDNA4CommandBuffer *recording) API_AVAILABLE(macos(26.0));

NS_ASSUME_NONNULL_END
#endif
