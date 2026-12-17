#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif

#if __has_include(<Metal/MTL4Compiler.h>)
#import <Metal/MTL4Compiler.h>
#if __has_include(<Metal/MTL4Archive.h>)
#import <Metal/MTL4Archive.h>
#endif
#if __has_include(<Metal/MTL4PipelineDataSetSerializer.h>)
#import <Metal/MTL4PipelineDataSetSerializer.h>
#endif
#import <Metal/MTL4BinaryFunction.h>
#import <Metal/MTL4BinaryFunctionDescriptor.h>
#import <Metal/MTL4ComputePipeline.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
#if __has_include(<Metal/MTL4LinkingDescriptor.h>)
#import <Metal/MTL4LinkingDescriptor.h>
#endif
#if __has_include(<Metal/MTL4StitchedFunctionDescriptor.h>)
#import <Metal/MTL4StitchedFunctionDescriptor.h>
#endif
#import <Metal/MTL4MeshRenderPipeline.h>
#import <Metal/MTL4SpecializedFunctionDescriptor.h>
#import <Metal/MTLTensor.h>

#include "garnet_tensor_pure.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include "garnet_mtl4_enc.h"
#include "garnet_mtl4_ml.h"

NS_ASSUME_NONNULL_BEGIN

GARNET_INTERNAL_EXTERN BOOL rdna4_mtl4_commands_available(NSError * _Nullable * _Nullable error);

typedef id _Nullable (^RDNA4MTL4Build)(NSError **);
typedef void (^RDNA4MTL4Compiled)(id _Nullable, NSError * _Nullable);

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4BinaryFunction : NSObject <MTL4BinaryFunction>
@property (readonly, nullable) NSString *name;
- (instancetype)initWithName:(NSString *)name function:(id<MTLFunction>)function
                    pipeline:(nullable id<MTLComputePipelineState>)pipeline;
- (id<MTLFunction>)rdna4Function;
@end

@implementation RDNA4MTL4BinaryFunction {
    id<MTLFunction> _function;
    MTLFunctionType _functionType;
    id<MTLComputePipelineState> _pipeline;
}
- (instancetype)initWithName:(NSString *)name function:(id<MTLFunction>)function
                    pipeline:(nullable id<MTLComputePipelineState>)pipeline {
    if (!(self = [super init])) return nil;
    _name = [name copy];
    _function = function;
    _functionType = function ? function.functionType : MTLFunctionTypeKernel;
    _pipeline = pipeline;
    return self;
}
- (MTLFunctionType)functionType { return _functionType; }
- (id<MTLFunction>)rdna4Function { return _function; }
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CompilerTask : NSObject <MTL4CompilerTask>
@property (readonly) id<MTL4Compiler> compiler;
- (instancetype)initWithCompiler:(id<MTL4Compiler>)compiler work:(dispatch_queue_t)work
                            build:(RDNA4MTL4Build)build completion:(RDNA4MTL4Compiled)completion;
@end

@implementation RDNA4MTL4CompilerTask {
    _Atomic NSInteger _status;
    dispatch_group_t _group;
}
- (instancetype)initWithCompiler:(id<MTL4Compiler>)compiler work:(dispatch_queue_t)work
                            build:(RDNA4MTL4Build)build completion:(RDNA4MTL4Compiled)completion {
    if (!(self = [super init])) return nil;
    _compiler = compiler;
    _group = dispatch_group_create();
    atomic_store(&_status, MTL4CompilerTaskStatusScheduled);
    dispatch_group_enter(_group);
    dispatch_async(work, ^{
        atomic_store(&self->_status, MTL4CompilerTaskStatusCompiling);
        NSError *error = nil;
        id result = build(&error);
        atomic_store(&self->_status, MTL4CompilerTaskStatusFinished);
        dispatch_group_leave(self->_group);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ completion(result, error); });
    });
    return self;
}
- (MTL4CompilerTaskStatus)status { return atomic_load(&_status); }
- (void)waitUntilCompleted { dispatch_group_wait(_group, DISPATCH_TIME_FOREVER); }
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4Archive : NSObject
#if __has_include(<Metal/MTL4Archive.h>)
<MTL4Archive>
#endif
@property (copy, atomic, nullable) NSString *label;
@property (readonly) id<MTLDevice> device;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device url:(NSURL *)url error:(NSError **)error;
- (RDNA4BinaryArchive *)rdna4BinaryArchive;
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4PipelineDataSetSerializer : NSObject
#if __has_include(<Metal/MTL4PipelineDataSetSerializer.h>)
<MTL4PipelineDataSetSerializer>
#endif
@property (copy, atomic, nullable) NSString *label;
@property (readonly) id<MTLDevice> device;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device
                             descriptor:(nullable MTL4PipelineDataSetSerializerDescriptor *)descriptor
                                  error:(NSError **)error;
- (void)rdna4RecordComputeDescriptor:(MTLComputePipelineDescriptor *)descriptor;
- (void)rdna4RecordRenderDescriptor:(MTLRenderPipelineDescriptor *)descriptor;
- (void)rdna4RecordBinaryFunctionName:(NSString *)name function:(id<MTLFunction>)function;
- (BOOL)serializeAsArchiveAndFlushToURL:(NSURL *)url error:(NSError **)error;
- (nullable NSData *)serializeAsPipelinesScriptWithError:(NSError **)error;
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4Compiler : NSObject <MTL4Compiler>
@property (readonly) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
@property (readonly, nullable) id<MTL4PipelineDataSetSerializer> pipelineDataSetSerializer;
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label
                    serializer:(nullable RDNA4MTL4PipelineDataSetSerializer *)serializer;
@end

static id _Nullable rdna4_mtl4_compile_error(NSError **error, NSString *message) {
    if (error) *error = rdna4_err(1, message);
    return nil;
}

API_AVAILABLE(macos(26.0))
static id<MTLFunction> _Nullable rdna4_mtl4_function(MTL4FunctionDescriptor *descriptor, id<MTLDevice> device, NSError **error) {
    if (!descriptor)
        return rdna4_mtl4_compile_error(error, @"Metal 4 compiler requires a non-nil function descriptor");
    MTL4SpecializedFunctionDescriptor *specialized = [descriptor isKindOfClass:MTL4SpecializedFunctionDescriptor.class] ?
        (MTL4SpecializedFunctionDescriptor *)descriptor : nil;
    MTL4FunctionDescriptor *base = specialized ? specialized.functionDescriptor : descriptor;
    Class stitchedCls = objc_getClass("MTL4StitchedFunctionDescriptor");
    if (stitchedCls && [base isKindOfClass:stitchedCls]) {
        id graph = [base respondsToSelector:sel_registerName("functionGraph")]
            ? ((id (*)(id, SEL))objc_msgSend)(base, sel_registerName("functionGraph")) : nil;
        NSArray<MTL4FunctionDescriptor *> *srcDescs = [base respondsToSelector:sel_registerName("functionDescriptors")]
            ? ((id (*)(id, SEL))objc_msgSend)(base, sel_registerName("functionDescriptors")) : nil;
        NSString *graphName = (graph && [graph respondsToSelector:sel_registerName("functionName")])
            ? ((id (*)(id, SEL))objc_msgSend)(graph, sel_registerName("functionName")) : nil;
        if (!graph || !graphName.length)
            return rdna4_mtl4_compile_error(error, @"Metal 4 stitched function requires a named functionGraph");
        NSMutableArray<id<MTLFunction>> *srcFunctions = [NSMutableArray arrayWithCapacity:srcDescs.count];
        for (MTL4FunctionDescriptor *srcDesc in srcDescs) {
            id<MTLFunction> srcFn = rdna4_mtl4_function(srcDesc, device, error);
            if (!srcFn) return nil;
            [srcFunctions addObject:srcFn];
        }
        MTLStitchedLibraryDescriptor *stitchDesc = [MTLStitchedLibraryDescriptor new];
        stitchDesc.functionGraphs = @[graph];
        stitchDesc.functions = srcFunctions;
        id<MTLLibrary> stitchedLib = [device newLibraryWithStitchedDescriptor:stitchDesc error:error];
        if (!stitchedLib) return nil;
        if (specialized) {
            MTLFunctionDescriptor *fnDesc = [MTLFunctionDescriptor functionDescriptor];
            fnDesc.name = graphName;
            fnDesc.specializedName = specialized.specializedName;
            fnDesc.constantValues = specialized.constantValues;
            return [stitchedLib newFunctionWithDescriptor:fnDesc error:error];
        }
        id<MTLFunction> stitchedFn = [stitchedLib newFunctionWithName:graphName];
        return stitchedFn ?: rdna4_mtl4_compile_error(error, @"Metal 4 stitched function was not found in stitched library");
    }
    if (![base isKindOfClass:MTL4LibraryFunctionDescriptor.class])
        return rdna4_mtl4_compile_error(error, @"Metal 4 compiler requires a library or stitched function descriptor");
    MTL4LibraryFunctionDescriptor *library = (MTL4LibraryFunctionDescriptor *)base;
    if (library.library.device != device || !library.name.length)
        return rdna4_mtl4_compile_error(error, @"Metal 4 function requires a named entry from a library on this device");
    if (specialized) {
        MTLFunctionDescriptor *function = [MTLFunctionDescriptor functionDescriptor];
        function.name = library.name;
        function.specializedName = specialized.specializedName;
        function.constantValues = specialized.constantValues;
        return [library.library newFunctionWithDescriptor:function error:error];
    }
    id<MTLFunction> function = [library.library newFunctionWithName:library.name];
    return function ?: rdna4_mtl4_compile_error(error, @"Metal 4 library function was not found");
}

API_AVAILABLE(macos(26.0))
static BOOL rdna4_mtl4_build_linked_functions(
    MTL4StaticLinkingDescriptor * _Nullable staticLink,
    MTL4PipelineStageDynamicLinkingDescriptor * _Nullable dynLink,
    id<MTLDevice> device,
    MTLLinkedFunctions * _Nullable * _Nonnull linkedOut,
    NSArray<id<MTLDynamicLibrary>> * _Nullable * _Nullable preloadedOut,
    NSUInteger * _Nullable maxCallStackDepthOut,
    BOOL * _Nullable hasBinaryFunctionsOut,
    NSError **error) {
    *linkedOut = nil;
    if (preloadedOut) *preloadedOut = nil;
    if (maxCallStackDepthOut) *maxCallStackDepthOut = 0;
    if (hasBinaryFunctionsOut) *hasBinaryFunctionsOut = NO;

    NSMutableArray<id<MTLFunction>> *fns = [NSMutableArray array];
    NSMutableArray<id<MTLFunction>> *privFns = [NSMutableArray array];
    NSMutableArray<id<MTLFunction>> *binFns = [NSMutableArray array];
    NSMutableDictionary<NSString *, NSArray<id<MTLFunction>> *> *groups = [NSMutableDictionary dictionary];

    for (MTL4FunctionDescriptor *fd in staticLink.functionDescriptors) {
        id<MTLFunction> f = rdna4_mtl4_function(fd, device, error);
        if (!f) return NO;
        [fns addObject:f];
    }
    for (MTL4FunctionDescriptor *fd in staticLink.privateFunctionDescriptors) {
        id<MTLFunction> f = rdna4_mtl4_function(fd, device, error);
        if (!f) return NO;
        [privFns addObject:f];
    }
    if (staticLink.groups.count) {
        for (NSString *gname in staticLink.groups) {
            NSArray<MTL4FunctionDescriptor *> *gdescs = staticLink.groups[gname];
            NSMutableArray<id<MTLFunction>> *gfns = [NSMutableArray arrayWithCapacity:gdescs.count];
            for (MTL4FunctionDescriptor *fd in gdescs) {
                id<MTLFunction> f = rdna4_mtl4_function(fd, device, error);
                if (!f) return NO;
                [gfns addObject:f];
            }
            groups[gname] = gfns;
        }
    }
    if (dynLink) {
        for (id<MTL4BinaryFunction> bf in dynLink.binaryLinkedFunctions) {
            if (![bf isKindOfClass:RDNA4MTL4BinaryFunction.class]) {
                rdna4_mtl4_compile_error(error, @"Metal 4 dynamic linking requires Garnet MTL4BinaryFunction objects");
                return NO;
            }
            id<MTLFunction> f = [(RDNA4MTL4BinaryFunction *)bf rdna4Function];
            if (!f || f.device != device) {
                rdna4_mtl4_compile_error(error, @"Metal 4 binary linked function belongs to another device or is invalid");
                return NO;
            }
            [binFns addObject:f];
        }
        if (dynLink.preloadedLibraries.count) {
            for (id<MTLDynamicLibrary> dl in dynLink.preloadedLibraries) {
                if (dl.device != device) {
                    rdna4_mtl4_compile_error(error, @"Metal 4 preloaded dynamic library belongs to another device");
                    return NO;
                }
            }
            if (preloadedOut) *preloadedOut = dynLink.preloadedLibraries;
        }
        if (maxCallStackDepthOut) *maxCallStackDepthOut = dynLink.maxCallStackDepth;
    }
    if (hasBinaryFunctionsOut) *hasBinaryFunctionsOut = binFns.count > 0;
    if (fns.count || privFns.count || binFns.count || groups.count) {
        MTLLinkedFunctions *linked = [MTLLinkedFunctions linkedFunctions];
        if (fns.count) linked.functions = fns;
        if (privFns.count) linked.privateFunctions = privFns;
        if (binFns.count) linked.binaryFunctions = binFns;
        if (groups.count) linked.groups = groups;
        *linkedOut = linked;
    }
    return YES;
}

API_AVAILABLE(macos(26.0))
static BOOL rdna4_mtl4_pipeline_options(MTL4PipelineOptions * _Nullable options, NSUInteger *legacyOptionsOut) {
    if (legacyOptionsOut) *legacyOptionsOut = 0;
    if (!options) return YES;
    if (options.shaderValidation == MTLShaderValidationEnabled) return NO;
    NSUInteger legacy = 0;
    if (options.shaderReflection & MTL4ShaderReflectionBindingInfo) legacy |= MTLPipelineOptionBindingInfo;
    if (options.shaderReflection & MTL4ShaderReflectionBufferTypeInfo) legacy |= MTLPipelineOptionBufferTypeInfo;
    if (legacyOptionsOut) *legacyOptionsOut = legacy;
    return YES;
}

API_AVAILABLE(macos(26.0))
static void rdna4_mtl4_color_attachments(MTL4RenderPipelineColorAttachmentDescriptorArray *source,
                                       MTLRenderPipelineColorAttachmentDescriptorArray *destination) {
    for (NSUInteger index = 0; index < 8; ++index) {
        MTL4RenderPipelineColorAttachmentDescriptor *input = source[index];
        MTLRenderPipelineColorAttachmentDescriptor *output = destination[index];
        output.pixelFormat = input.pixelFormat;
        output.blendingEnabled = input.blendingState == MTL4BlendStateEnabled;
        output.sourceRGBBlendFactor = input.sourceRGBBlendFactor;
        output.destinationRGBBlendFactor = input.destinationRGBBlendFactor;
        output.rgbBlendOperation = input.rgbBlendOperation;
        output.sourceAlphaBlendFactor = input.sourceAlphaBlendFactor;
        output.destinationAlphaBlendFactor = input.destinationAlphaBlendFactor;
        output.alphaBlendOperation = input.alphaBlendOperation;
        output.writeMask = input.writeMask;
    }
}

API_AVAILABLE(macos(26.0))
static NSArray<id<MTLBinaryArchive>> * _Nullable rdna4_mtl4_lookup_archives(
    NSArray<id<MTL4Archive>> * _Nullable archives, id<MTLDevice> device, NSError **error) {
    if (!archives.count) return nil;
    NSMutableArray<id<MTLBinaryArchive>> *resolved = [NSMutableArray arrayWithCapacity:archives.count];
    for (id obj in archives) {
        if (![obj isKindOfClass:RDNA4MTL4Archive.class]) {
            if (error) *error = rdna4_err(1, @"Metal 4 lookupArchives contains an incompatible archive");
            return nil;
        }
        RDNA4MTL4Archive *arch = (RDNA4MTL4Archive *)obj;
        if (arch.device != device) {
            if (error) *error = rdna4_err(1, @"Metal 4 lookupArchives contains an archive from another device");
            return nil;
        }
        [resolved addObject:(id<MTLBinaryArchive>)[arch rdna4BinaryArchive]];
    }
    return resolved;
}

@implementation RDNA4MTL4Archive {
    RDNA4BinaryArchive *_archive;
}
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device url:(NSURL *)url error:(NSError **)error {
    if (!(self = [super init])) return nil;
    if (!device || !url || !url.isFileURL || !url.path.length) {
        if (error) *error = [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorInvalidFile
            userInfo:@{ NSLocalizedDescriptionKey: @"Metal 4 archive requires a valid local GRBA file URL" }];
        return nil;
    }
    MTLBinaryArchiveDescriptor *desc = [MTLBinaryArchiveDescriptor new];
    desc.url = url;
    _archive = [[RDNA4BinaryArchive alloc] initWithDevice:device descriptor:desc error:error];
    if (!_archive) return nil;
    _device = device;
    return self;
}
- (RDNA4BinaryArchive *)rdna4BinaryArchive { return _archive; }
- (nullable id<MTLComputePipelineState>)rdna4NewComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                                                          dynamicLinkingDescriptor:(nullable MTL4PipelineStageDynamicLinkingDescriptor *)link
                                                                             error:(NSError **)error {
    RDNA4MTL4Compiler *compiler = [[RDNA4MTL4Compiler alloc] initWithDevice:_device label:nil serializer:nil];
    MTL4CompilerTaskOptions *opts = [MTL4CompilerTaskOptions new];
    opts.lookupArchives = @[(id<MTL4Archive>)self];
    return [compiler newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:link
                                       compilerTaskOptions:opts error:error];
}
- (nullable id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                                                                        error:(NSError **)error {
    return [self rdna4NewComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil error:error];
}
- (nullable id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                                                     dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)link
                                                                        error:(NSError **)error {
    return [self rdna4NewComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:link error:error];
}
- (nullable id<MTLRenderPipelineState>)rdna4NewRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                                        dynamicLinkingDescriptor:(nullable MTL4RenderPipelineDynamicLinkingDescriptor *)link
                                                                           error:(NSError **)error {
    RDNA4MTL4Compiler *compiler = [[RDNA4MTL4Compiler alloc] initWithDevice:_device label:nil serializer:nil];
    MTL4CompilerTaskOptions *opts = [MTL4CompilerTaskOptions new];
    opts.lookupArchives = @[(id<MTL4Archive>)self];
    return [compiler newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:link
                                      compilerTaskOptions:opts error:error];
}
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                                                      error:(NSError **)error {
    return [self rdna4NewRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil error:error];
}
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                                   dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)link
                                                                      error:(NSError **)error {
    return [self rdna4NewRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:link error:error];
}
- (nullable id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
                                                             error:(NSError **)error {
    RDNA4MTL4Compiler *compiler = [[RDNA4MTL4Compiler alloc] initWithDevice:_device label:nil serializer:nil];
    MTL4CompilerTaskOptions *opts = [MTL4CompilerTaskOptions new];
    opts.lookupArchives = @[(id<MTL4Archive>)self];
    return [compiler newBinaryFunctionWithDescriptor:descriptor compilerTaskOptions:opts error:error];
}
@end

@implementation RDNA4MTL4PipelineDataSetSerializer {
    RDNA4BinaryArchive *_archive;
    NSUInteger _configuration;
}
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device
                             descriptor:(nullable MTL4PipelineDataSetSerializerDescriptor *)descriptor
                                  error:(NSError **)error {
    if (!(self = [super init])) return nil;
    if (!device) {
        if (error) *error = rdna4_err(1, @"Metal 4 pipeline dataset serializer requires a device");
        return nil;
    }
    MTLBinaryArchiveDescriptor *baDesc = [MTLBinaryArchiveDescriptor new];
    _archive = [[RDNA4BinaryArchive alloc] initWithDevice:device descriptor:baDesc error:error];
    if (!_archive) return nil;
    _device = device;
    _configuration = (descriptor && [descriptor respondsToSelector:@selector(configuration)])
        ? (NSUInteger)[descriptor configuration] : 0u;
    return self;
}
- (NSUInteger)rdna4Configuration { return _configuration; }
- (void)rdna4RecordComputeDescriptor:(MTLComputePipelineDescriptor *)descriptor {
    if (!descriptor) return;
    NSError *ignored = nil;
    (void)[_archive addComputePipelineFunctionsWithDescriptor:descriptor error:&ignored];
}
- (void)rdna4RecordRenderDescriptor:(MTLRenderPipelineDescriptor *)descriptor {
    if (!descriptor) return;
    NSError *ignored = nil;
    (void)[_archive addRenderPipelineFunctionsWithDescriptor:descriptor error:&ignored];
}
- (void)rdna4RecordBinaryFunctionName:(NSString *)name function:(id<MTLFunction>)function {
    if (!name.length || !function) return;
    NSError *ignored = nil;
    (void)[_archive rdna4AddBinaryFunctionWithName:name function:function error:&ignored];
}
- (BOOL)serializeAsArchiveAndFlushToURL:(NSURL *)url error:(NSError **)error {
    return [_archive serializeToURL:url error:error];
}
- (nullable NSData *)serializeAsPipelinesScriptWithError:(NSError **)error {
    if (error) *error = nil;
    return [_archive rdna4SerializePipelinesScriptWithError:error];
}
@end

@implementation RDNA4MTL4Compiler {
    dispatch_queue_t _work;
    RDNA4MTL4PipelineDataSetSerializer *_serializer;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label
                    serializer:(nullable RDNA4MTL4PipelineDataSetSerializer *)serializer {
    if (!(self = [super init])) return nil;
    _device = device;
    _label = [label copy];
    _serializer = serializer;
    _work = dispatch_queue_create("garnet.metal4.compiler", DISPATCH_QUEUE_SERIAL);
    return self;
}
- (nullable id<MTL4PipelineDataSetSerializer>)pipelineDataSetSerializer {
    return (id<MTL4PipelineDataSetSerializer>)_serializer;
}

- (nullable id<MTLLibrary>)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)descriptor error:(NSError **)error {
    if (error) *error = nil;
    NSString *source = descriptor.source;
    if (!source.length) return rdna4_mtl4_compile_error(error, @"Metal 4 library requires source");
    id<MTLLibrary> library = [_device newLibraryWithSource:source options:descriptor.options error:error];
    if (descriptor.name) library.label = descriptor.name;
    return library;
}
- (nullable id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error {
    return [_device newDynamicLibrary:library error:error];
}
- (nullable id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error {
    return [_device newDynamicLibraryWithURL:url error:error];
}

- (nullable id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options error:error];
}
- (nullable id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
    dynamicLinkingDescriptor:(nullable MTL4PipelineStageDynamicLinkingDescriptor *)link
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    if (error) *error = nil;
    NSUInteger legacyOpts = 0;
    if (!rdna4_mtl4_pipeline_options(descriptor.options, &legacyOpts))
        return rdna4_mtl4_compile_error(error, @"Metal 4 shader validation is unavailable");
    NSArray<id<MTLBinaryArchive>> *archives = nil;
    if (options.lookupArchives.count) {
        archives = rdna4_mtl4_lookup_archives(options.lookupArchives, _device, error);
        if (!archives) return nil;
    }
    MTLLinkedFunctions *linked = nil;
    NSArray<id<MTLDynamicLibrary>> *preloaded = nil;
    NSUInteger maxCallStackDepth = 0;
    BOOL hasBinaryLinks = NO;
    if (!rdna4_mtl4_build_linked_functions(descriptor.staticLinkingDescriptor, link, _device,
                                           &linked, &preloaded, &maxCallStackDepth, &hasBinaryLinks, error))
        return nil;
    id<MTLFunction> function = rdna4_mtl4_function(descriptor.computeFunctionDescriptor, _device, error);
    if (!function) return nil;
    MTLComputePipelineDescriptor *legacy = [MTLComputePipelineDescriptor new];
    if (descriptor.label) legacy.label = descriptor.label;
    legacy.computeFunction = function;
    legacy.threadGroupSizeIsMultipleOfThreadExecutionWidth = descriptor.threadGroupSizeIsMultipleOfThreadExecutionWidth;
    legacy.maxTotalThreadsPerThreadgroup = descriptor.maxTotalThreadsPerThreadgroup;
    legacy.requiredThreadsPerThreadgroup = descriptor.requiredThreadsPerThreadgroup;
    legacy.supportIndirectCommandBuffers = descriptor.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
    legacy.supportAddingBinaryFunctions = descriptor.supportBinaryLinking || hasBinaryLinks;
    if (linked) legacy.linkedFunctions = linked;
    if (preloaded.count) legacy.preloadedLibraries = preloaded;
    if (maxCallStackDepth) legacy.maxCallStackDepth = maxCallStackDepth;
    if (archives.count) legacy.binaryArchives = archives;
    id stageIn = rdna4x_prop(descriptor, "stageInputDescriptor");
    if ([stageIn isKindOfClass:MTLStageInputOutputDescriptor.class]) {
        legacy.stageInputDescriptor = (MTLStageInputOutputDescriptor *)stageIn;
    }
    id<MTLComputePipelineState> pso = [_device newComputePipelineStateWithDescriptor:legacy options:legacyOpts reflection:NULL error:error];
    if (pso && _serializer) [_serializer rdna4RecordComputeDescriptor:legacy];
    return pso;
}

- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options error:error];
}
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
    dynamicLinkingDescriptor:(nullable MTL4RenderPipelineDynamicLinkingDescriptor *)link
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    if (error) *error = nil;
    NSUInteger legacyOpts = 0;
    if (!rdna4_mtl4_pipeline_options(descriptor.options, &legacyOpts))
        return rdna4_mtl4_compile_error(error, @"Metal 4 shader validation is unavailable");
    NSArray<id<MTLBinaryArchive>> *archives = nil;
    if (options.lookupArchives.count) {
        archives = rdna4_mtl4_lookup_archives(options.lookupArchives, _device, error);
        if (!archives) return nil;
    }
    if ([descriptor isKindOfClass:MTL4RenderPipelineDescriptor.class]) {
        MTL4RenderPipelineDescriptor *render = (MTL4RenderPipelineDescriptor *)descriptor;
        if (render.colorAttachmentMappingState)
            return rdna4_mtl4_compile_error(error, @"Metal 4 color attachment remapping is unavailable");
        MTLLinkedFunctions *vLinked = nil, *fLinked = nil;
        NSArray<id<MTLDynamicLibrary>> *vPreloaded = nil, *fPreloaded = nil;
        NSUInteger vMaxDepth = 0, fMaxDepth = 0;
        BOOL vHasBin = NO, fHasBin = NO;
        if (!rdna4_mtl4_build_linked_functions(render.vertexStaticLinkingDescriptor, link.vertexLinkingDescriptor,
                                               _device, &vLinked, &vPreloaded, &vMaxDepth, &vHasBin, error))
            return nil;
        if (!rdna4_mtl4_build_linked_functions(render.fragmentStaticLinkingDescriptor, link.fragmentLinkingDescriptor,
                                               _device, &fLinked, &fPreloaded, &fMaxDepth, &fHasBin, error))
            return nil;
        MTLRenderPipelineDescriptor *legacy = [MTLRenderPipelineDescriptor new];
        legacy.vertexFunction = rdna4_mtl4_function(render.vertexFunctionDescriptor, _device, error);
        if (!legacy.vertexFunction) return nil;
        if (render.fragmentFunctionDescriptor) {
            legacy.fragmentFunction = rdna4_mtl4_function(render.fragmentFunctionDescriptor, _device, error);
            if (!legacy.fragmentFunction) return nil;
        }
        if (render.label) legacy.label = render.label;
        legacy.vertexDescriptor = render.vertexDescriptor;
        legacy.rasterSampleCount = render.rasterSampleCount ?: 1;
        legacy.alphaToCoverageEnabled = render.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
        legacy.alphaToOneEnabled = render.alphaToOneState == MTL4AlphaToOneStateEnabled;
        legacy.rasterizationEnabled = render.rasterizationEnabled;
        legacy.maxVertexAmplificationCount = render.maxVertexAmplificationCount ?: 1;
        legacy.inputPrimitiveTopology = render.inputPrimitiveTopology;
        legacy.supportIndirectCommandBuffers = render.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
        legacy.supportAddingVertexBinaryFunctions = render.supportVertexBinaryLinking || vHasBin;
        legacy.supportAddingFragmentBinaryFunctions = render.supportFragmentBinaryLinking || fHasBin;
        if (vLinked) legacy.vertexLinkedFunctions = vLinked;
        if (fLinked) legacy.fragmentLinkedFunctions = fLinked;
        if (vPreloaded.count) legacy.vertexPreloadedLibraries = vPreloaded;
        if (fPreloaded.count) legacy.fragmentPreloadedLibraries = fPreloaded;
        if (vMaxDepth) legacy.maxVertexCallStackDepth = vMaxDepth;
        if (fMaxDepth) legacy.maxFragmentCallStackDepth = fMaxDepth;
        if (archives.count) legacy.binaryArchives = archives;
        rdna4_mtl4_color_attachments(render.colorAttachments, legacy.colorAttachments);
        id<MTLRenderPipelineState> pso = legacyOpts
            ? [_device newRenderPipelineStateWithDescriptor:legacy options:legacyOpts reflection:NULL error:error]
            : [_device newRenderPipelineStateWithDescriptor:legacy error:error];
        if (pso && _serializer) [_serializer rdna4RecordRenderDescriptor:legacy];
        return pso;
    }
    if ([descriptor isKindOfClass:MTL4MeshRenderPipelineDescriptor.class]) {
        MTL4MeshRenderPipelineDescriptor *mesh = (MTL4MeshRenderPipelineDescriptor *)descriptor;
        if (mesh.colorAttachmentMappingState)
            return rdna4_mtl4_compile_error(error, @"Metal 4 color attachment remapping is unavailable");
        MTLLinkedFunctions *oLinked = nil, *mLinked = nil, *fLinked = nil;
        if (!rdna4_mtl4_build_linked_functions(mesh.objectStaticLinkingDescriptor, link.objectLinkingDescriptor,
                                               _device, &oLinked, NULL, NULL, NULL, error))
            return nil;
        if (!rdna4_mtl4_build_linked_functions(mesh.meshStaticLinkingDescriptor, link.meshLinkingDescriptor,
                                               _device, &mLinked, NULL, NULL, NULL, error))
            return nil;
        if (!rdna4_mtl4_build_linked_functions(mesh.fragmentStaticLinkingDescriptor, link.fragmentLinkingDescriptor,
                                               _device, &fLinked, NULL, NULL, NULL, error))
            return nil;
        MTLMeshRenderPipelineDescriptor *legacy = [MTLMeshRenderPipelineDescriptor new];
        legacy.meshFunction = rdna4_mtl4_function(mesh.meshFunctionDescriptor, _device, error);
        if (!legacy.meshFunction) return nil;
        if (mesh.objectFunctionDescriptor) {
            legacy.objectFunction = rdna4_mtl4_function(mesh.objectFunctionDescriptor, _device, error);
            if (!legacy.objectFunction) return nil;
        }
        if (mesh.fragmentFunctionDescriptor) {
            legacy.fragmentFunction = rdna4_mtl4_function(mesh.fragmentFunctionDescriptor, _device, error);
            if (!legacy.fragmentFunction) return nil;
        }
        if (mesh.label) legacy.label = mesh.label;
        legacy.maxTotalThreadsPerObjectThreadgroup = mesh.maxTotalThreadsPerObjectThreadgroup;
        legacy.maxTotalThreadsPerMeshThreadgroup = mesh.maxTotalThreadsPerMeshThreadgroup;
        legacy.requiredThreadsPerObjectThreadgroup = mesh.requiredThreadsPerObjectThreadgroup;
        legacy.requiredThreadsPerMeshThreadgroup = mesh.requiredThreadsPerMeshThreadgroup;
        legacy.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = mesh.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth;
        legacy.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = mesh.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth;
        legacy.payloadMemoryLength = mesh.payloadMemoryLength;
        legacy.maxTotalThreadgroupsPerMeshGrid = mesh.maxTotalThreadgroupsPerMeshGrid;
        legacy.rasterSampleCount = mesh.rasterSampleCount ?: 1;
        legacy.alphaToCoverageEnabled = mesh.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
        legacy.alphaToOneEnabled = mesh.alphaToOneState == MTL4AlphaToOneStateEnabled;
        legacy.rasterizationEnabled = mesh.rasterizationEnabled;
        legacy.maxVertexAmplificationCount = mesh.maxVertexAmplificationCount ?: 1;
        legacy.supportIndirectCommandBuffers = mesh.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
        if (oLinked) legacy.objectLinkedFunctions = oLinked;
        if (mLinked) legacy.meshLinkedFunctions = mLinked;
        if (fLinked) legacy.fragmentLinkedFunctions = fLinked;
        if (archives.count) legacy.binaryArchives = archives;
        rdna4_mtl4_color_attachments(mesh.colorAttachments, legacy.colorAttachments);
        return [_device newRenderPipelineStateWithMeshDescriptor:legacy options:legacyOpts reflection:NULL error:error];
    }
    return rdna4_mtl4_compile_error(error, @"Metal 4 tile pipelines are unavailable");
}

- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)descriptor
    pipeline:(id<MTLRenderPipelineState>)pipeline error:(NSError **)error {
    if (error) *error = nil;
    NSUInteger legacyOpts = 0;
    if (!rdna4_mtl4_pipeline_options(descriptor.options, &legacyOpts))
        return rdna4_mtl4_compile_error(error, @"Metal 4 shader validation is unavailable");
    if (![pipeline isKindOfClass:RDNA4RenderPipelineState.class] || pipeline.device != _device)
        return rdna4_mtl4_compile_error(error, @"Metal 4 pipeline specialization requires a Garnet render pipeline on this device");
    if (![descriptor isKindOfClass:MTL4RenderPipelineDescriptor.class])
        return rdna4_mtl4_compile_error(error, @"Metal 4 tile or unsupported pipeline specialization is unavailable");
    MTL4RenderPipelineDescriptor *render = (MTL4RenderPipelineDescriptor *)descriptor;
    if (render.colorAttachmentMappingState)
        return rdna4_mtl4_compile_error(error, @"Metal 4 color attachment remapping is unavailable");
    MTLRenderPipelineDescriptor *baseDesc = [(RDNA4RenderPipelineState *)pipeline rdna4BaseDescriptor];
    if (!baseDesc)
        return rdna4_mtl4_compile_error(error, @"Base render pipeline has no descriptor snapshot for specialization");
    MTLRenderPipelineDescriptor *specialized = [baseDesc copy];
    if (render.label) specialized.label = render.label;
    if (render.vertexFunctionDescriptor) {
        specialized.vertexFunction = rdna4_mtl4_function(render.vertexFunctionDescriptor, _device, error);
        if (!specialized.vertexFunction) return nil;
    }
    if (render.fragmentFunctionDescriptor) {
        specialized.fragmentFunction = rdna4_mtl4_function(render.fragmentFunctionDescriptor, _device, error);
        if (!specialized.fragmentFunction) return nil;
    }
    if (render.vertexDescriptor) specialized.vertexDescriptor = render.vertexDescriptor;
    if (render.rasterSampleCount) specialized.rasterSampleCount = render.rasterSampleCount;
    if (render.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled ||
        render.alphaToCoverageState == MTL4AlphaToCoverageStateDisabled)
        specialized.alphaToCoverageEnabled = render.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
    if (render.alphaToOneState == MTL4AlphaToOneStateEnabled ||
        render.alphaToOneState == MTL4AlphaToOneStateDisabled)
        specialized.alphaToOneEnabled = render.alphaToOneState == MTL4AlphaToOneStateEnabled;
    specialized.rasterizationEnabled = render.rasterizationEnabled;
    if (render.maxVertexAmplificationCount) specialized.maxVertexAmplificationCount = render.maxVertexAmplificationCount;
    if (render.inputPrimitiveTopology != MTLPrimitiveTopologyClassUnspecified)
        specialized.inputPrimitiveTopology = render.inputPrimitiveTopology;
    for (NSUInteger index = 0; index < 8; ++index) {
        MTL4RenderPipelineColorAttachmentDescriptor *input = render.colorAttachments[index];
        MTLRenderPipelineColorAttachmentDescriptor *output = specialized.colorAttachments[index];
        if (input.pixelFormat != MTLPixelFormatInvalid) output.pixelFormat = input.pixelFormat;
        if (input.blendingState == MTL4BlendStateEnabled || input.blendingState == MTL4BlendStateDisabled) {
            output.blendingEnabled = input.blendingState == MTL4BlendStateEnabled;
            output.sourceRGBBlendFactor = input.sourceRGBBlendFactor;
            output.destinationRGBBlendFactor = input.destinationRGBBlendFactor;
            output.rgbBlendOperation = input.rgbBlendOperation;
            output.sourceAlphaBlendFactor = input.sourceAlphaBlendFactor;
            output.destinationAlphaBlendFactor = input.destinationAlphaBlendFactor;
            output.alphaBlendOperation = input.alphaBlendOperation;
        }
        output.writeMask = input.writeMask;
    }
    BOOL gplActive = (RDNA4R.m2vrt.active && RDNA4R.m2vrt.mtl4_compiler &&
                      RDNA4R.m2vrt.api.mtl4_compiler_supports_gpl &&
                      RDNA4R.m2vrt.api.mtl4_compiler_supports_gpl(RDNA4R.m2vrt.mtl4_compiler) != 0) ||
                     RDNA4R.coreDev.feats.gpl;
    if (gplActive) {
        RDNA4LOG("MTL4Compiler GPL specialization active for render pipeline '%s'",
                 specialized.label.UTF8String ?: "<unlabeled>");
    }
    id<MTLRenderPipelineState> pso = legacyOpts
        ? [_device newRenderPipelineStateWithDescriptor:specialized options:legacyOpts reflection:NULL error:error]
        : [_device newRenderPipelineStateWithDescriptor:specialized error:error];
    if (pso && _serializer) [_serializer rdna4RecordRenderDescriptor:specialized];
    return pso;
}
- (nullable id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options error:(NSError **)error {
    if (error) *error = nil;
    const MTL4BinaryFunctionOptions allowedOpts = MTL4BinaryFunctionOptionNone | MTL4BinaryFunctionOptionPipelineIndependent;
    if (!descriptor.name.length || (descriptor.options & ~allowedOpts) != 0)
        return rdna4_mtl4_compile_error(error, @"Metal 4 binary compilation requires a name and supported options");
    NSArray<id<MTLBinaryArchive>> *archives = nil;
    if (options.lookupArchives.count) {
        archives = rdna4_mtl4_lookup_archives(options.lookupArchives, _device, error);
        if (!archives) return nil;
    }
    id<MTLFunction> function = rdna4_mtl4_function(descriptor.functionDescriptor, _device, error);
    if (!function) return nil;
    id<MTLComputePipelineState> pipeline = nil;
    if (function.functionType == MTLFunctionTypeKernel && !(descriptor.options & MTL4BinaryFunctionOptionPipelineIndependent)) {
        MTLComputePipelineDescriptor *legacy = [MTLComputePipelineDescriptor new];
        legacy.computeFunction = function;
        if (archives.count) legacy.binaryArchives = archives;
        pipeline = [_device newComputePipelineStateWithDescriptor:legacy options:0 reflection:NULL error:error];
        if (![pipeline isKindOfClass:RDNA4ComputePipelineState.class] || [(RDNA4ComputePipelineState *)pipeline noop])
            return rdna4_mtl4_compile_error(error, @"Metal 4 binary kernel could not be compiled");
    }
    if (_serializer) [_serializer rdna4RecordBinaryFunctionName:descriptor.name function:function];
    return [[RDNA4MTL4BinaryFunction alloc] initWithName:descriptor.name function:function pipeline:pipeline];
}
- (nullable id<MTL4MachineLearningPipelineState>)newMachineLearningPipelineStateWithDescriptor:(MTL4MachineLearningPipelineDescriptor *)descriptor
    error:(NSError **)error {
    if (error) *error = nil;
#if __has_include(<Metal/MTL4MachineLearningPipeline.h>) && __has_include(<Metal/MTL4MachineLearningCommandEncoder.h>)
    return rdna4_mtl4_ml_pipeline_new(_device, descriptor, error);
#else
    (void)descriptor;
    return rdna4_mtl4_compile_error(error, @"Metal 4 machine learning pipelines are unavailable");
#endif
}

#define RDNA4_MTL4_BUILD(expression) \
    return [[RDNA4MTL4CompilerTask alloc] initWithCompiler:self work:_work build:^id(NSError **error) { \
        return (expression); \
    } completion:(RDNA4MTL4Compiled)completion]

- (id<MTL4CompilerTask>)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)descriptor completionHandler:(MTLNewLibraryCompletionHandler)completion {
    MTL4LibraryDescriptor *snapshot = [descriptor copy];
    RDNA4_MTL4_BUILD([self newLibraryWithDescriptor:snapshot error:error]);
}
- (id<MTL4CompilerTask>)newDynamicLibrary:(id<MTLLibrary>)library completionHandler:(MTLNewDynamicLibraryCompletionHandler)completion {
    RDNA4_MTL4_BUILD([self newDynamicLibrary:library error:error]);
}
- (id<MTL4CompilerTask>)newDynamicLibraryWithURL:(NSURL *)url completionHandler:(MTLNewDynamicLibraryCompletionHandler)completion {
    RDNA4_MTL4_BUILD([self newDynamicLibraryWithURL:url error:error]);
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options completionHandler:(MTLNewComputePipelineStateCompletionHandler)completion {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options completionHandler:completion];
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
    dynamicLinkingDescriptor:(nullable MTL4PipelineStageDynamicLinkingDescriptor *)link
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options completionHandler:(MTLNewComputePipelineStateCompletionHandler)completion {
    MTL4ComputePipelineDescriptor *snapshot = [descriptor copy];
    options = [options copy]; link = [link copy];
    RDNA4_MTL4_BUILD([self newComputePipelineStateWithDescriptor:snapshot dynamicLinkingDescriptor:link compilerTaskOptions:options error:error]);
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completion {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options completionHandler:completion];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
    dynamicLinkingDescriptor:(nullable MTL4RenderPipelineDynamicLinkingDescriptor *)link
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completion {
    MTL4PipelineDescriptor *snapshot = [descriptor copy];
    options = [options copy]; link = [link copy];
    RDNA4_MTL4_BUILD([self newRenderPipelineStateWithDescriptor:snapshot dynamicLinkingDescriptor:link compilerTaskOptions:options error:error]);
}
- (id<MTL4CompilerTask>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)descriptor
    pipeline:(id<MTLRenderPipelineState>)pipeline completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completion {
    RDNA4_MTL4_BUILD([self newRenderPipelineStateBySpecializationWithDescriptor:descriptor pipeline:pipeline error:error]);
}
- (id<MTL4CompilerTask>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
    compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options completionHandler:(MTL4NewBinaryFunctionCompletionHandler)completion {
    RDNA4_MTL4_BUILD([self newBinaryFunctionWithDescriptor:descriptor compilerTaskOptions:options error:error]);
}
- (id<MTL4CompilerTask>)newMachineLearningPipelineStateWithDescriptor:(MTL4MachineLearningPipelineDescriptor *)descriptor
    completionHandler:(MTL4NewMachineLearningPipelineStateCompletionHandler)completion {
    MTL4MachineLearningPipelineDescriptor *snapshot = [descriptor copy];
    RDNA4_MTL4_BUILD([self newMachineLearningPipelineStateWithDescriptor:snapshot error:error]);
}
#undef RDNA4_MTL4_BUILD
@end

#if __has_include(<Metal/MTL4Archive.h>)
GARNET_INTERNAL id _Nullable rdna4_mtl4_archive_new(id device, NSURL * _Nullable url, NSError * _Nullable * _Nullable error) API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(error)) return nil;
    return [[RDNA4MTL4Archive alloc] initWithDevice:(id<MTLDevice>)device url:url error:error];
}
#endif

@implementation GarnetDevice (GarnetMetal4Compiler)
- (nullable id<MTL4Compiler>)newCompilerWithDescriptor:(MTL4CompilerDescriptor *)descriptor error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (!rdna4_mtl4_commands_available(error)) return nil;
    RDNA4MTL4PipelineDataSetSerializer *serializer = nil;
    if (descriptor.pipelineDataSetSerializer) {
        if (![descriptor.pipelineDataSetSerializer isKindOfClass:RDNA4MTL4PipelineDataSetSerializer.class] ||
            [(RDNA4MTL4PipelineDataSetSerializer *)descriptor.pipelineDataSetSerializer device] != (id<MTLDevice>)self)
            return rdna4_mtl4_compile_error(error, @"Incompatible Metal 4 pipeline dataset serializer");
        serializer = (RDNA4MTL4PipelineDataSetSerializer *)descriptor.pipelineDataSetSerializer;
    }
    return [[RDNA4MTL4Compiler alloc] initWithDevice:(id<MTLDevice>)self label:descriptor.label serializer:serializer];
}
#if __has_include(<Metal/MTL4PipelineDataSetSerializer.h>)
- (nullable id<MTL4PipelineDataSetSerializer>)newPipelineDataSetSerializerWithDescriptor:(MTL4PipelineDataSetSerializerDescriptor *)descriptor
                                                                                   error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (!rdna4_mtl4_commands_available(error)) return nil;
    return (id<MTL4PipelineDataSetSerializer>)[[RDNA4MTL4PipelineDataSetSerializer alloc] initWithDevice:(id<MTLDevice>)self
                                                                                             descriptor:descriptor
                                                                                                  error:error];
}
- (nullable id<MTL4PipelineDataSetSerializer>)newPipelineDataSetSerializerWithDescriptor:(MTL4PipelineDataSetSerializerDescriptor *)descriptor API_AVAILABLE(macos(26.0)) {
    return [self newPipelineDataSetSerializerWithDescriptor:descriptor error:NULL];
}
#endif
@end

API_AVAILABLE(macos(26.0))
static BOOL rdna4_mtl4_tensor_layout(MTLTensorDescriptor *descriptor, rdna4_tensor_layout *layout) {
    _Static_assert(MTL_TENSOR_MAX_RANK == RDNA4_TENSOR_MAX_RANK, "tensor rank ABI");
    MTLTensorExtents *shape = descriptor.dimensions, *strides = descriptor.strides;
    const NSUInteger rank = shape.rank;
    if (!shape || rank > RDNA4_TENSOR_MAX_RANK || (strides && strides.rank != rank) ||
        (descriptor.usage & ~(MTLTensorUsageCompute | MTLTensorUsageRender | MTLTensorUsageMachineLearning))) return NO;
    unsigned elementBits = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
    switch (descriptor.dataType) {
    case MTLTensorDataTypeInt4: case MTLTensorDataTypeUInt4: elementBits = 4; break;
    case MTLTensorDataTypeInt8: case MTLTensorDataTypeUInt8: elementBits = 8; break;
    case MTLTensorDataTypeFloat16: case MTLTensorDataTypeBFloat16:
    case MTLTensorDataTypeInt16: case MTLTensorDataTypeUInt16: elementBits = 16; break;
    case MTLTensorDataTypeFloat32:
    case MTLTensorDataTypeInt32: case MTLTensorDataTypeUInt32: elementBits = 32; break;
    default: return NO;
    }
#pragma clang diagnostic pop
    int64_t extents[RDNA4_TENSOR_MAX_RANK], elementStrides[RDNA4_TENSOR_MAX_RANK];
    for (NSUInteger dimension = 0; dimension < rank; ++dimension) {
        extents[dimension] = [shape extentAtDimensionIndex:dimension];
        if (strides) elementStrides[dimension] = [strides extentAtDimensionIndex:dimension];
    }
    return rdna4_tensor_plan_bits(rank, extents, strides ? elementStrides : NULL, elementBits, layout);
}

API_AVAILABLE(macos(26.0))
@interface RDNA4Tensor : NSObject <MTLTensor>
@property (nullable, copy, atomic) NSString *label;
- (nullable instancetype)initWithBacking:(RDNA4Buffer *)backing offset:(NSUInteger)offset view:(BOOL)view
                    descriptor:(MTLTensorDescriptor *)descriptor layout:(rdna4_tensor_layout)layout;
@end

static char rdna4_tensor_backing_key;
static char rdna4_tensor_matrix_key;
static char rdna4_tensor_ml_info_key;

typedef struct { uint64_t address, size; NSUInteger type; } RDNA4TensorMatrixRange;

GARNET_INTERNAL RDNA4Buffer *rdna4_mtl4_tensor_backing(RDNA4Buffer *descriptor) {
    RDNA4Buffer *backing = descriptor ? objc_getAssociatedObject(descriptor, &rdna4_tensor_backing_key) : nil;
    return [backing rdna4ResourceAliasable] ? nil : backing;
}

GARNET_INTERNAL RDNA4Buffer *rdna4_mtl4_tensor_matrix_range(RDNA4Buffer *descriptor,
    NSUInteger type, uint64_t *address, uint64_t *size) {
    RDNA4Buffer *backing = rdna4_mtl4_tensor_backing(descriptor);
    if (!backing) return nil;
    NSData *data = objc_getAssociatedObject(descriptor, &rdna4_tensor_matrix_key);
    const RDNA4TensorMatrixRange *range = data.bytes;
    if (!range || range->type != type) return nil;
    *address = range->address;
    *size = range->size;
    return backing;
}

GARNET_INTERNAL RDNA4Buffer * _Nullable rdna4_mtl4_lookup_tensor(id device, uint64_t resource) {
    VkDeviceSize offset;
    RDNA4Buffer *metadata = rdna4_mtl4_lookup_buffer(device, resource, sizeof(rdna4_tensor_gpu_descriptor), &offset);
    if (!metadata || offset) return nil;
    return rdna4_mtl4_tensor_backing(metadata) ? metadata : nil;
}

GARNET_INTERNAL BOOL rdna4_mtl4_lookup_tensor_ml_info(
    id device, uint64_t resource,
    RDNA4Buffer * _Nullable * _Nonnull backingOut,
    garnet_mtl4_ml_tensor_info_t * _Nonnull infoOut) API_AVAILABLE(macos(26.0)) {
    *backingOut = nil;
    RDNA4Buffer *metadata = rdna4_mtl4_lookup_tensor(device, resource);
    if (!metadata) return NO;
    RDNA4Buffer *backing = rdna4_mtl4_tensor_backing(metadata);
    if (!backing || [backing device] != device) return NO;
    NSData *data = objc_getAssociatedObject(metadata, &rdna4_tensor_ml_info_key);
    if (!data || data.length != sizeof(*infoOut)) return NO;
    memcpy(infoOut, data.bytes, sizeof(*infoOut));
    *backingOut = backing;
    return YES;
}

@implementation RDNA4Tensor {
    RDNA4Buffer *_backing;
    RDNA4Buffer *_gpuDescriptor;
    MTLTensorDescriptor *_descriptor;
    rdna4_tensor_layout _layout;
    NSUInteger _offset;
    BOOL _view;
}
- (nullable instancetype)initWithBacking:(RDNA4Buffer *)backing offset:(NSUInteger)offset view:(BOOL)view
                    descriptor:(MTLTensorDescriptor *)descriptor layout:(rdna4_tensor_layout)layout {
    if ((self = [super init])) {
        _backing = backing;
        _descriptor = [descriptor copy];
        _layout = layout;
        _offset = offset;
        _view = view;
        const NSUInteger rank = _descriptor.dimensions.rank;
        int64_t extents[RDNA4_TENSOR_MAX_RANK];
        for (NSUInteger dimension = 0; dimension < rank; ++dimension)
            extents[dimension] = [_descriptor.dimensions extentAtDimensionIndex:dimension];
        const uint64_t base = [backing gpuAddress];
        rdna4_tensor_gpu_descriptor gpu;
        if (!base || offset > UINT64_MAX - base || [backing rdna4HostReadOnly] ||
            !rdna4_tensor_gpu_plan(rank, extents, &layout, base + offset, &gpu)) return nil;
        _gpuDescriptor = (RDNA4Buffer *)[(id<MTLDevice>)backing.device newBufferWithBytes:&gpu
            length:sizeof(gpu) options:MTLResourceStorageModeShared];
        if (![_gpuDescriptor gpuAddress]) return nil;
        objc_setAssociatedObject(_gpuDescriptor, &rdna4_tensor_backing_key, backing, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        garnet_mtl4_ml_tensor_info_t mlInfo;
        memset(&mlInfo, 0, sizeof(mlInfo));
        mlInfo.rank = (uint32_t)rank;
        mlInfo.mtl_data_type = (uint32_t)_descriptor.dataType;
        mlInfo.buffer_offset = (uint64_t)offset;
        for (NSUInteger dimension = 0; dimension < rank; ++dimension) mlInfo.extents[dimension] = extents[dimension];
        mlInfo.layout = layout;
        objc_setAssociatedObject(_gpuDescriptor, &rdna4_tensor_ml_info_key,
            [NSData dataWithBytes:&mlInfo length:sizeof(mlInfo)], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        if (rank == 2) {
            const RDNA4TensorMatrixRange range = {.address = gpu.address, .size = layout.bytes, .type = _descriptor.dataType};
            objc_setAssociatedObject(_gpuDescriptor, &rdna4_tensor_matrix_key,
                [NSData dataWithBytes:&range length:sizeof(range)], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        if (view && !_descriptor.strides) {
            NSInteger strides[RDNA4_TENSOR_MAX_RANK];
            for (NSUInteger dimension = 0; dimension < rank; ++dimension) {
                if (layout.element_bits == 4u) {
                    strides[dimension] = dimension == 0 ? 1 : (NSInteger)(layout.byte_strides[dimension] * 2u);
                } else {
                    strides[dimension] = (NSInteger)(layout.byte_strides[dimension] / (layout.element_bits / 8u));
                }
            }
            _descriptor.strides = [[MTLTensorExtents alloc] initWithRank:rank values:rank ? strides : NULL];
        }
    }
    return self;
}
- (id<MTLDevice>)device { return [_backing device]; }
- (MTLCPUCacheMode)cpuCacheMode { return [_backing cpuCacheMode]; }
- (MTLStorageMode)storageMode { return [_backing storageMode]; }
- (MTLHazardTrackingMode)hazardTrackingMode { return [_backing hazardTrackingMode]; }
- (MTLResourceOptions)resourceOptions { return [_backing resourceOptions]; }
- (NSUInteger)unfilteredResourceOptions { return [_backing resourceOptions]; }
- (BOOL)isComplete { return [_backing isComplete]; }
- (BOOL)isWriteComplete { return [_backing isWriteComplete]; }
- (void)waitUntilComplete { [_backing waitUntilComplete]; }
- (nullable id<MTLHeap>)heap { return [_backing heap]; }
- (NSUInteger)heapOffset { return self.heap ? [_backing heapOffset] + _offset : 0; }
- (NSUInteger)allocatedSize { return _view ? 0 : [_backing allocatedSize]; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return [_backing setPurgeableState:state]; }
- (BOOL)isAliasable { return [_backing isAliasable]; }
- (void)makeAliasable {
    [NSException raise:NSInvalidArgumentException format:@"Tensor backing cannot be made aliasable through a tensor"];
}
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)owner { return [_backing setOwnerWithIdentity:owner]; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){._impl = [_gpuDescriptor gpuAddress]}; }
- (nullable id<MTLBuffer>)buffer { return _view ? (id<MTLBuffer>)_backing : nil; }
- (NSUInteger)bufferOffset { return _offset; }
- (MTLTensorExtents *)dimensions { return _descriptor.dimensions; }
- (nullable MTLTensorExtents *)strides { return _descriptor.strides; }
- (MTLTensorDataType)dataType { return _descriptor.dataType; }
- (MTLTensorUsage)usage { return _descriptor.usage; }

- (void)rdna4CopySlice:(MTLTensorExtents *)origin extent:(MTLTensorExtents *)extent
                 host:(void *)host strides:(MTLTensorExtents *)strides upload:(BOOL)upload {
    const NSUInteger rank = _descriptor.dimensions.rank;
    uint8_t *mapped = [_backing contents];
    if (!mapped || [_backing isAliasable] || (upload && [_backing rdna4HostReadOnly]))
        [NSException raise:NSInvalidArgumentException format:@"Tensor backing is not accessible to the CPU"];
    if (!host || !origin || !extent || !strides || origin.rank != rank || extent.rank != rank || strides.rank != rank)
        [NSException raise:NSInvalidArgumentException format:@"Invalid tensor slice arguments"];
    int64_t shape[RDNA4_TENSOR_MAX_RANK], offsets[RDNA4_TENSOR_MAX_RANK];
    int64_t sizes[RDNA4_TENSOR_MAX_RANK], steps[RDNA4_TENSOR_MAX_RANK];
    for (NSUInteger dimension = 0; dimension < rank; ++dimension) {
        shape[dimension] = [_descriptor.dimensions extentAtDimensionIndex:dimension];
        offsets[dimension] = [origin extentAtDimensionIndex:dimension];
        sizes[dimension] = [extent extentAtDimensionIndex:dimension];
        steps[dimension] = [strides extentAtDimensionIndex:dimension];
    }
    if (!rdna4_tensor_copy_slice(rank, shape, &_layout, offsets, sizes, steps, mapped + _offset, host, upload))
        [NSException raise:NSInvalidArgumentException format:@"Tensor slice is out of bounds or has invalid strides"];
    if (upload) [_backing didModifyRange:NSMakeRange(_offset, _layout.bytes)];
}
- (void)replaceSliceOrigin:(MTLTensorExtents *)origin sliceDimensions:(MTLTensorExtents *)extent
                 withBytes:(const void *)bytes strides:(MTLTensorExtents *)strides {
    [self rdna4CopySlice:origin extent:extent host:(void *)bytes strides:strides upload:YES];
}
- (void)getBytes:(void *)bytes strides:(MTLTensorExtents *)strides
 fromSliceOrigin:(MTLTensorExtents *)origin sliceDimensions:(MTLTensorExtents *)extent {
    [self rdna4CopySlice:origin extent:extent host:bytes strides:strides upload:NO];
}
- (void)rdna4AddTensorBuffersToSet:(NSMutableSet *)buffers device:(id)device {
    if (!buffers || [_backing device] != device) return;
    if (![_backing isAliasable]) [buffers addObject:_backing];
    if (_gpuDescriptor && ![_gpuDescriptor isAliasable]) [buffers addObject:_gpuDescriptor];
}
- (BOOL)rdna4CopyInfoForDevice:(id<MTLDevice>)device
                       backing:(RDNA4Buffer * _Nullable * _Nonnull)backingOut
                        offset:(NSUInteger *)offsetOut
                          rank:(size_t *)rankOut
                      elemBits:(unsigned *)elemBitsOut
                       extents:(int64_t *)extentsOut
                        layout:(rdna4_tensor_layout *)layoutOut {
    if ([_backing device] != device || [_backing isAliasable]) return NO;
    const NSUInteger rank = _descriptor.dimensions.rank;
    if (rank > RDNA4_TENSOR_MAX_RANK) return NO;
    for (NSUInteger d = 0; d < rank; ++d)
        extentsOut[d] = [_descriptor.dimensions extentAtDimensionIndex:d];
    *backingOut = _backing;
    *offsetOut = _offset;
    *rankOut = (size_t)rank;
    *elemBitsOut = _layout.element_bits;
    *layoutOut = _layout;
    return YES;
}
@end

GARNET_INTERNAL BOOL rdna4_mtl4_tensor_copy_info(
    id<MTLTensor> tensor, id<MTLDevice> device,
    RDNA4Buffer * _Nullable * _Nonnull backingOut, NSUInteger *offsetOut,
    size_t *rankOut, unsigned *elemBitsOut,
    int64_t *extentsOut, rdna4_tensor_layout *layoutOut) API_AVAILABLE(macos(26.0)) {
    if (![tensor isKindOfClass:RDNA4Tensor.class]) return NO;
    return [(RDNA4Tensor *)tensor rdna4CopyInfoForDevice:device backing:backingOut offset:offsetOut
                                                    rank:rankOut elemBits:elemBitsOut
                                                 extents:extentsOut layout:layoutOut];
}

API_AVAILABLE(macos(26.0))
static id _Nullable rdna4_tensor_error(NSError **error, MTLTensorError code, NSString *message) {
    if (error) *error = [NSError errorWithDomain:MTLTensorDomain code:code userInfo:@{NSLocalizedDescriptionKey:message}];
    return nil;
}

@implementation GarnetDevice (GarnetMetal4Tensor)
- (MTLSizeAndAlign)tensorSizeAndAlignWithDescriptor:(MTLTensorDescriptor *)descriptor API_AVAILABLE(macos(26.0)) {
    rdna4_tensor_layout layout;
    if (!rdna4_mtl4_tensor_layout(descriptor, &layout) || !rdna4_mtl4_commands_available(NULL))
        return (MTLSizeAndAlign){0};
    return [(id<MTLDevice>)self heapBufferSizeAndAlignWithLength:layout.bytes options:descriptor.resourceOptions];
}
- (nullable id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (!rdna4_mtl4_commands_available(error)) return nil;
    rdna4_tensor_layout layout;
    if (descriptor.strides || !rdna4_mtl4_tensor_layout(descriptor, &layout))
        return rdna4_tensor_error(error, MTLTensorErrorInvalidDescriptor, @"Invalid standalone tensor descriptor");
    RDNA4Buffer *buffer = [(id)self newBufferWithLength:layout.bytes options:descriptor.resourceOptions];
    if (!buffer) return rdna4_tensor_error(error, MTLTensorErrorInternalError, @"Cannot allocate tensor backing");
    RDNA4Tensor *tensor = [[RDNA4Tensor alloc] initWithBacking:buffer offset:0 view:NO descriptor:descriptor layout:layout];
    return tensor ?: rdna4_tensor_error(error, MTLTensorErrorInternalError, @"Cannot allocate GPU tensor descriptor");
}
@end

@implementation RDNA4Buffer (GarnetMetal4Tensor)
- (nullable id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor offset:(NSUInteger)offset
                                          error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (!rdna4_mtl4_commands_available(error)) return nil;
    rdna4_tensor_layout layout;
    const NSUInteger length = [self length];
    if (!rdna4_mtl4_tensor_layout(descriptor, &layout) || offset > length || layout.bytes > length - offset ||
        offset % layout.alignment || [self isAliasable])
        return rdna4_tensor_error(error, MTLTensorErrorInvalidDescriptor, @"Tensor view exceeds its backing buffer or is misaligned");
    RDNA4Tensor *tensor = [[RDNA4Tensor alloc] initWithBacking:self offset:offset view:YES descriptor:descriptor layout:layout];
    return tensor ?: rdna4_tensor_error(error, MTLTensorErrorInternalError, @"Cannot allocate GPU tensor view descriptor");
}
@end

NS_ASSUME_NONNULL_END
#endif
