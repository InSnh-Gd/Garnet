#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#endif

#if __has_include(<Metal/MTL4MachineLearningPipeline.h>) && \
    __has_include(<Metal/MTL4MachineLearningCommandEncoder.h>) && \
    __has_include(<Metal/MTL4ArgumentTable.h>) && \
    __has_include(<Metal/MTL4Compiler.h>)

#import <Metal/MTL4LibraryFunctionDescriptor.h>
#import <Metal/MTLTensor.h>
#include "garnet_mtl4_ml.h"

NS_ASSUME_NONNULL_BEGIN

GARNET_INTERNAL_EXTERN BOOL rdna4_mtl4_commands_available(NSError * _Nullable * _Nullable error);

// Compile-time ABI parity checks against macOS 26 Metal 4 headers.
_Static_assert((uint64_t)MTLStageMachineLearning == RDNA4MTL4_STAGE_MACHINE_LEARNING, "MTLStageMachineLearning ABI");
_Static_assert((uint32_t)MTLTensorDataTypeNone     == GARNET_ML_MTL_DTYPE_NONE,     "MTLTensorDataTypeNone ABI");
_Static_assert((uint32_t)MTLTensorDataTypeFloat32  == GARNET_ML_MTL_DTYPE_FLOAT32,  "MTLTensorDataTypeFloat32 ABI");
_Static_assert((uint32_t)MTLTensorDataTypeFloat16  == GARNET_ML_MTL_DTYPE_FLOAT16,  "MTLTensorDataTypeFloat16 ABI");
_Static_assert((uint32_t)MTLTensorDataTypeBFloat16 == GARNET_ML_MTL_DTYPE_BFLOAT16, "MTLTensorDataTypeBFloat16 ABI");
_Static_assert((uint32_t)MTLTensorDataTypeInt8     == GARNET_ML_MTL_DTYPE_INT8,     "MTLTensorDataTypeInt8 ABI");
_Static_assert((uint32_t)MTLTensorDataTypeUInt8    == GARNET_ML_MTL_DTYPE_UINT8,    "MTLTensorDataTypeUInt8 ABI");
_Static_assert((uint32_t)MTLTensorDataTypeInt16    == GARNET_ML_MTL_DTYPE_INT16,    "MTLTensorDataTypeInt16 ABI");
_Static_assert((uint32_t)MTLTensorDataTypeUInt16   == GARNET_ML_MTL_DTYPE_UINT16,   "MTLTensorDataTypeUInt16 ABI");
_Static_assert((uint32_t)MTLTensorDataTypeInt32    == GARNET_ML_MTL_DTYPE_INT32,    "MTLTensorDataTypeInt32 ABI");
_Static_assert((uint32_t)MTLTensorDataTypeUInt32   == GARNET_ML_MTL_DTYPE_UINT32,   "MTLTensorDataTypeUInt32 ABI");

// Dynamic MPS & MPSGraph runtime loader (resolved via dlopen to avoid hard framework links).

@protocol RDNA4MPSGraphProxy <NSObject>
@optional
+ (nullable id)deviceWithMTLDevice:(id<MTLDevice>)metalDevice;
+ (nullable id)descriptorWithDataType:(uint32_t)dataType shape:(NSArray<NSNumber *> *)shape;
+ (nullable id)commandBufferWithCommandBuffer:(id<MTLCommandBuffer>)commandBuffer;
- (nullable instancetype)initWithMPSGraphPackageAtURL:(NSURL *)url compilationDescriptor:(nullable id)desc;
- (nullable instancetype)initWithShape:(nullable NSArray<NSNumber *> *)shape dataType:(uint32_t)dataType;
- (nullable instancetype)initWithMTLBuffer:(id<MTLBuffer>)buffer shape:(NSArray<NSNumber *> *)shape dataType:(uint32_t)dataType;
- (nullable instancetype)initWithBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset descriptor:(id)descriptor;
- (nullable instancetype)initWithMPSNDArray:(id)ndarray;
- (nullable NSArray *)feedTensors;
- (nullable NSArray *)targetTensors;
- (nullable NSArray<NSNumber *> *)shape;
- (uint32_t)dataType;
- (void)specializeWithDevice:(nullable id)device inputTypes:(NSArray *)inputTypes compilationDescriptor:(nullable id)desc;
- (nullable NSArray *)getOutputTypesWithMPSGraphDevice:(nullable id)device inputTypes:(NSArray *)inputTypes compilationDescriptor:(nullable id)desc;
- (nullable NSArray *)getOutputTypesWithDevice:(nullable id)device inputTypes:(NSArray *)inputTypes compilationDescriptor:(nullable id)desc;
- (nullable NSArray *)encodeToCommandBuffer:(id)commandBuffer inputsArray:(NSArray *)inputs resultsArray:(nullable NSArray *)results executionDescriptor:(nullable id)desc;
- (nullable id)mpsndarray;
- (void)exportDataWithCommandBuffer:(id<MTLCommandBuffer>)commandBuffer toBuffer:(id<MTLBuffer>)buffer destinationDataType:(uint32_t)dataType offset:(NSUInteger)offset rowStrides:(nullable const NSInteger *)rowStrides;
@end

typedef struct {
    BOOL ready;
    Class mpsGraphExecutable;
    Class mpsGraphDevice;
    Class mpsGraphCompilationDescriptor;
    Class mpsGraphShapedType;
    Class mpsGraphTensorData;
    Class mpsGraphExecDescriptor;
    Class mpsCommandBuffer;
    Class mpsNDArray;
    Class mpsNDArrayDescriptor;
} RDNA4MLRuntime;

static const RDNA4MLRuntime *rdna4_ml_runtime(void) {
    static RDNA4MLRuntime rt;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        (void)dlopen("/System/Library/Frameworks/MetalPerformanceShaders.framework/MetalPerformanceShaders",
                     RTLD_LAZY | RTLD_LOCAL);
        (void)dlopen("/System/Library/Frameworks/MetalPerformanceShadersGraph.framework/MetalPerformanceShadersGraph",
                     RTLD_LAZY | RTLD_LOCAL);
        rt.mpsGraphExecutable            = NSClassFromString(@"MPSGraphExecutable");
        rt.mpsGraphDevice                = NSClassFromString(@"MPSGraphDevice");
        rt.mpsGraphCompilationDescriptor = NSClassFromString(@"MPSGraphCompilationDescriptor");
        rt.mpsGraphShapedType            = NSClassFromString(@"MPSGraphShapedType");
        rt.mpsGraphTensorData            = NSClassFromString(@"MPSGraphTensorData");
        rt.mpsGraphExecDescriptor        = NSClassFromString(@"MPSGraphExecutableExecutionDescriptor");
        rt.mpsCommandBuffer              = NSClassFromString(@"MPSCommandBuffer");
        rt.mpsNDArray                    = NSClassFromString(@"MPSNDArray");
        rt.mpsNDArrayDescriptor          = NSClassFromString(@"MPSNDArrayDescriptor");
        rt.ready = (rt.mpsGraphExecutable && rt.mpsGraphDevice && rt.mpsGraphCompilationDescriptor &&
                    rt.mpsGraphShapedType && rt.mpsGraphTensorData && rt.mpsGraphExecDescriptor &&
                    rt.mpsCommandBuffer && rt.mpsNDArray && rt.mpsNDArrayDescriptor);
    });
    return &rt;
}

static id _Nullable rdna4_ml_error(NSError * _Nullable * _Nullable error, NSString *message) {
    if (error) *error = rdna4_err(1, message);
    return nil;
}

static id _Nullable rdna4_ml_lib_error(NSError * _Nullable * _Nullable error, NSString *message) {
    if (error) {
        *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                     code:MTLLibraryErrorInternal
                                 userInfo:@{ NSLocalizedDescriptionKey: message }];
    }
    return nil;
}

// ---- Validated .mtlpackage library metadata & fallback MTLLibrary ----

static char rdna4_ml_pkg_info_key;

@interface RDNA4MLPackageInfo : NSObject
@property (readonly, nonatomic) NSURL *packageURL;
@property (readonly, nonatomic) NSURL *mpsGraphPackageURL;
- (instancetype)initWithPackageURL:(NSURL *)packageURL mpsGraphPackageURL:(NSURL *)mpsURL;
@end

@implementation RDNA4MLPackageInfo
- (instancetype)initWithPackageURL:(NSURL *)packageURL mpsGraphPackageURL:(NSURL *)mpsURL {
    if (!(self = [super init])) return nil;
    _packageURL = [packageURL copy];
    _mpsGraphPackageURL = [mpsURL copy];
    return self;
}
@end

// Minimal fallback MTLLibrary used only if -[super newLibraryWithURL:error:] declines a valid
// .mtlpackage on GarnetDevice; standard macOS 26 loads reuse _MTLMLLibrary with associated metadata.
API_AVAILABLE(macos(26.0))
@interface RDNA4MLLibrary : NSObject <MTLLibrary>
@property (nullable, copy, atomic) NSString *label;
@property (readonly) id<MTLDevice> device;
@property (readonly) NSArray<NSString *> *functionNames;
@property (readonly) MTLLibraryType type;
@property (nullable, readonly) NSString *installName;
- (instancetype)initWithDevice:(id<MTLDevice>)device info:(RDNA4MLPackageInfo *)info;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
@implementation RDNA4MLLibrary {
    RDNA4MLPackageInfo *_info;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device info:(RDNA4MLPackageInfo *)info {
    if (!(self = [super init])) return nil;
    _device = device;
    _info = info;
    _functionNames = @[@"main"];
    _type = MTLLibraryTypeExecutable;
    objc_setAssociatedObject(self, &rdna4_ml_pkg_info_key, info, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return self;
}
- (nullable id<MTLFunction>)newFunctionWithName:(NSString *)name {
    (void)name;
    return nil;
}
- (nullable id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)constantValues error:(NSError **)error {
    (void)name; (void)constantValues;
    return rdna4_ml_lib_error(error, @"Direct shader function lookup is not supported on ML libraries");
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)constantValues completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    (void)name; (void)constantValues;
    NSError *err = nil;
    (void)rdna4_ml_lib_error(&err, @"Direct shader function lookup is not supported on ML libraries");
    if (completionHandler) completionHandler(nil, err);
}
- (nullable id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor error:(NSError **)error {
    (void)descriptor;
    return rdna4_ml_lib_error(error, @"Direct shader function lookup is not supported on ML libraries");
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    (void)descriptor;
    NSError *err = nil;
    (void)rdna4_ml_lib_error(&err, @"Direct shader function lookup is not supported on ML libraries");
    if (completionHandler) completionHandler(nil, err);
}
- (nullable id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor error:(NSError **)error {
    (void)descriptor;
    return rdna4_ml_lib_error(error, @"Intersection functions are not supported on ML libraries");
}
- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor completionHandler:(void (^)(id<MTLFunction> _Nullable, NSError * _Nullable))completionHandler {
    (void)descriptor;
    NSError *err = nil;
    (void)rdna4_ml_lib_error(&err, @"Intersection functions are not supported on ML libraries");
    if (completionHandler) completionHandler(nil, err);
}
@end
#pragma clang diagnostic pop

GARNET_INTERNAL id<MTLLibrary> _Nullable rdna4_mtl4_ml_load_library_url(
    id<MTLDevice> device,
    NSURL *url,
    id<MTLLibrary> _Nullable (^superLoader)(NSError * _Nullable * _Nullable),
    BOOL *handledOut,
    NSError * _Nullable * _Nullable error) API_AVAILABLE(macos(26.0)) {
    if (handledOut) *handledOut = NO;
    if (!device || !url || !url.isFileURL) return nil;

    const char *fsPath = url.fileSystemRepresentation;
    if (!fsPath || !fsPath[0]) return nil;

    const BOOL hasMtlPkgExt = [url.pathExtension.lowercaseString isEqualToString:@"mtlpackage"];
    struct stat st;
    const BOOL isDir = (lstat(fsPath, &st) == 0 && S_ISDIR(st.st_mode));
    if (!hasMtlPkgExt && !isDir) return nil;

    if (handledOut) *handledOut = YES;

    garnet_mtl4_ml_package_t pkg;
    const garnet_mtl4_ml_status_t stCode = garnet_mtl4_ml_open_package(fsPath, &pkg);
    if (stCode != GARNET_MTL4_ML_OK) {
        return rdna4_ml_lib_error(error,
            [NSString stringWithFormat:@"Invalid Metal ML package: %s", garnet_mtl4_ml_status_str(stCode)]);
    }

    NSString *mpsPathStr = [NSString stringWithUTF8String:pkg.mps_pkg_path];
    if (!mpsPathStr.length)
        return rdna4_ml_lib_error(error, @"Invalid MPSGraph package path");
    NSURL *mpsURL = [NSURL fileURLWithPath:mpsPathStr isDirectory:YES];
    RDNA4MLPackageInfo *info = [[RDNA4MLPackageInfo alloc] initWithPackageURL:url mpsGraphPackageURL:mpsURL];

    NSError *superErr = nil;
    id<MTLLibrary> lib = superLoader ? superLoader(&superErr) : nil;
    if (lib) {
        objc_setAssociatedObject(lib, &rdna4_ml_pkg_info_key, info, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return lib;
    }

    if (!rdna4_ml_runtime()->ready) {
        if (error) *error = superErr ?: rdna4_err(1, @"MetalPerformanceShadersGraph runtime is unavailable");
        return nil;
    }
    return [[RDNA4MLLibrary alloc] initWithDevice:device info:info];
}

// ---- Reflection objects (MTLBinding / MTLTensorBinding / MTL4MachineLearningPipelineReflection) ----

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4TensorBinding : NSObject <MTLTensorBinding>
@property (readonly) NSString *name;
@property (readonly) MTLBindingType type;
@property (readonly) MTLBindingAccess access;
@property (readonly) NSUInteger index;
@property (readonly, getter=isUsed) BOOL used;
@property (readonly, getter=isArgument) BOOL argument;
@property (readonly) MTLTensorDataType tensorDataType;
@property (readonly) MTLDataType indexType;
@property (nullable, readonly) MTLTensorExtents *dimensions;
- (instancetype)initWithName:(NSString *)name spec:(const garnet_mtl4_ml_tensor_spec_t *)spec;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
@implementation RDNA4MTL4TensorBinding
- (instancetype)initWithName:(NSString *)name spec:(const garnet_mtl4_ml_tensor_spec_t *)spec {
    if (!(self = [super init])) return nil;
    _name = [name copy];
    _type = MTLBindingTypeTensor;
    _access = spec->is_output ? MTLBindingAccessWriteOnly : MTLBindingAccessReadOnly;
    _index = (NSUInteger)spec->buffer_index;
    _used = YES;
    _argument = YES;
    _tensorDataType = (MTLTensorDataType)spec->mtl_data_type;
    _indexType = MTLDataTypeInt;
    NSInteger dims[RDNA4_TENSOR_MAX_RANK];
    for (uint32_t d = 0u; d < spec->rank; ++d) dims[d] = (NSInteger)spec->mtl_extents[d];
    _dimensions = [[MTLTensorExtents alloc] initWithRank:spec->rank values:spec->rank ? dims : NULL];
    return self;
}
@end
#pragma clang diagnostic pop

static char rdna4_ml_refl_bindings_key;

__attribute__((ns_returns_retained))
static id rdna4_ml_refl_init_imp(__attribute__((ns_consumed)) id self, SEL _cmd) {
    (void)_cmd;
    return self;
}

static NSArray<id<MTLBinding>> *rdna4_ml_refl_bindings_imp(id self, SEL _cmd) {
    (void)_cmd;
    NSArray<id<MTLBinding>> *bindings = objc_getAssociatedObject(self, &rdna4_ml_refl_bindings_key);
    return bindings ?: @[];
}

API_AVAILABLE(macos(26.0))
static MTL4MachineLearningPipelineReflection * _Nullable rdna4_ml_make_reflection(NSArray<id<MTLBinding>> *bindings) {
    static Class reflCls = Nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class base = NSClassFromString(@"MTL4MachineLearningPipelineReflection");
        if (!base) return;
        Class sub = objc_allocateClassPair(base, "RDNA4MTL4MachineLearningPipelineReflection", 0);
        if (!sub) return;
        (void)class_addMethod(sub, @selector(init), (IMP)rdna4_ml_refl_init_imp, "@@:");
        (void)class_addMethod(sub, @selector(bindings), (IMP)rdna4_ml_refl_bindings_imp, "@@:");
        objc_registerClassPair(sub);
        reflCls = sub;
    });
    if (!reflCls) return nil;
    id obj = [reflCls new];
    if (!obj) return nil;
    objc_setAssociatedObject(obj, &rdna4_ml_refl_bindings_key, [bindings copy], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return (MTL4MachineLearningPipelineReflection *)obj;
}

// ---- RDNA4MTL4MachineLearningPipelineState ----

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4MachineLearningPipelineState : NSObject <MTL4MachineLearningPipelineState>
@property (readonly) id<MTLDevice> device;
@property (nullable, readonly) NSString *label;
@property (nullable, readonly) MTL4MachineLearningPipelineReflection *reflection;
@property (readonly) NSUInteger intermediatesHeapSize;
@property (readonly) NSUInteger allocatedSize;
- (instancetype)initWithDevice:(id<MTLDevice>)device
                         label:(nullable NSString *)label
                    executable:(id<RDNA4MPSGraphProxy>)executable
                    reflection:(nullable MTL4MachineLearningPipelineReflection *)reflection
                         specs:(const garnet_mtl4_ml_tensor_spec_t *)specs
                     feedCount:(uint32_t)feedCount
                   targetCount:(uint32_t)targetCount;
- (id<RDNA4MPSGraphProxy>)rdna4Executable;
- (const garnet_mtl4_ml_tensor_spec_t *)rdna4Specs;
- (uint32_t)rdna4FeedCount;
- (uint32_t)rdna4TargetCount;
@end

@implementation RDNA4MTL4MachineLearningPipelineState {
    id<RDNA4MPSGraphProxy> _executable;
    garnet_mtl4_ml_tensor_spec_t _specs[GARNET_MTL4_ML_MAX_TENSORS];
    uint32_t _feedCount;
    uint32_t _targetCount;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device
                         label:(nullable NSString *)label
                    executable:(id<RDNA4MPSGraphProxy>)executable
                    reflection:(nullable MTL4MachineLearningPipelineReflection *)reflection
                         specs:(const garnet_mtl4_ml_tensor_spec_t *)specs
                     feedCount:(uint32_t)feedCount
                   targetCount:(uint32_t)targetCount {
    if (!(self = [super init])) return nil;
    _device = device;
    _label = [label copy];
    _executable = executable;
    _reflection = reflection;
    _feedCount = feedCount;
    _targetCount = targetCount;
    const uint32_t total = feedCount + targetCount;
    if (total && total <= GARNET_MTL4_ML_MAX_TENSORS)
        memcpy(_specs, specs, total * sizeof(_specs[0]));
    _intermediatesHeapSize = 0u;
    _allocatedSize = 0u;
    return self;
}
- (id<RDNA4MPSGraphProxy>)rdna4Executable { return _executable; }
- (const garnet_mtl4_ml_tensor_spec_t *)rdna4Specs { return _specs; }
- (uint32_t)rdna4FeedCount { return _feedCount; }
- (uint32_t)rdna4TargetCount { return _targetCount; }
@end

static BOOL rdna4_ml_extract_mps_shape(id<RDNA4MPSGraphProxy> tensorOrType,
                                       uint32_t *rankOut, int64_t *shapeOut, uint32_t *dtypeOut) {
    if (!tensorOrType ||
        ![tensorOrType respondsToSelector:@selector(shape)] ||
        ![tensorOrType respondsToSelector:@selector(dataType)])
        return NO;
    NSArray<NSNumber *> *shape = [tensorOrType shape];
    const uint32_t dtype = [tensorOrType dataType];
    if (!shape || shape.count > RDNA4_TENSOR_MAX_RANK) return NO;
    *rankOut = (uint32_t)shape.count;
    *dtypeOut = dtype;
    for (NSUInteger i = 0; i < shape.count; ++i) shapeOut[i] = shape[i].longLongValue;
    return YES;
}

static NSArray<NSNumber *> *rdna4_ml_shape_array(uint32_t rank, const int64_t *mpsShape) {
    NSMutableArray<NSNumber *> *arr = [NSMutableArray arrayWithCapacity:rank];
    for (uint32_t i = 0u; i < rank; ++i) [arr addObject:@(mpsShape[i])];
    return arr;
}

GARNET_INTERNAL id<MTL4MachineLearningPipelineState> _Nullable rdna4_mtl4_ml_pipeline_new(
    id<MTLDevice> device,
    MTL4MachineLearningPipelineDescriptor * _Nullable descriptor,
    NSError * _Nullable * _Nullable error) API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(error)) return nil;
    if (!device || !descriptor || ![descriptor isKindOfClass:MTL4MachineLearningPipelineDescriptor.class])
        return rdna4_ml_error(error, @"Metal 4 ML pipeline requires a valid MTL4MachineLearningPipelineDescriptor");

    MTL4FunctionDescriptor *fnBase = descriptor.machineLearningFunctionDescriptor;
    if (!fnBase || ![fnBase isKindOfClass:MTL4LibraryFunctionDescriptor.class])
        return rdna4_ml_error(error, @"Metal 4 ML pipeline requires an MTL4LibraryFunctionDescriptor");

    MTL4LibraryFunctionDescriptor *fnDesc = (MTL4LibraryFunctionDescriptor *)fnBase;
    id<MTLLibrary> library = fnDesc.library;
    NSString *fnName = fnDesc.name;
    if (!library || library.device != device || !fnName.length)
        return rdna4_ml_error(error, @"Metal 4 ML pipeline requires a named entry from an ML library on this device");

    NSArray<NSString *> *libFuncs = library.functionNames;
    if (libFuncs.count && ![libFuncs containsObject:fnName])
        return rdna4_ml_error(error, [NSString stringWithFormat:@"Metal 4 ML function '%@' not found in library", fnName]);

    RDNA4MLPackageInfo *pkgInfo = objc_getAssociatedObject(library, &rdna4_ml_pkg_info_key);
    if (!pkgInfo || !pkgInfo.mpsGraphPackageURL.isFileURL)
        return rdna4_ml_error(error, @"Metal 4 ML library was not loaded from a validated .mtlpackage bundle");

    const RDNA4MLRuntime *rt = rdna4_ml_runtime();
    if (!rt->ready)
        return rdna4_ml_error(error, @"MetalPerformanceShadersGraph runtime is unavailable");

    id graphDevice = [(Class<RDNA4MPSGraphProxy>)rt->mpsGraphDevice deviceWithMTLDevice:device];
    if (!graphDevice)
        return rdna4_ml_error(error, @"Failed to create MPSGraphDevice for GarnetDevice");

    id compDesc = [rt->mpsGraphCompilationDescriptor new];
    id<RDNA4MPSGraphProxy> executable = nil;
    @try {
        executable = [(id<RDNA4MPSGraphProxy>)[rt->mpsGraphExecutable alloc]
            initWithMPSGraphPackageAtURL:pkgInfo.mpsGraphPackageURL compilationDescriptor:compDesc];
    } @catch (NSException *ex) {
        return rdna4_ml_error(error,
            [NSString stringWithFormat:@"Failed to load MPSGraphExecutable: %@", ex.reason ?: ex.name]);
    }
    if (!executable)
        return rdna4_ml_error(error, @"Failed to initialize MPSGraphExecutable from .mtlpackage");

    NSArray<id<MTLBinding>> *nativeBindings = nil;
    SEL libReflSel = sel_registerName("reflectionForFunctionWithName:");
    if ([library respondsToSelector:libReflSel]) {
        id nativeRefl = ((id (*)(id, SEL, id))objc_msgSend)(library, libReflSel, fnName);
        if ([nativeRefl respondsToSelector:@selector(bindings)])
            nativeBindings = [(MTL4MachineLearningPipelineReflection *)nativeRefl bindings];
    }

    NSArray *feedTensors = [executable feedTensors];
    NSArray *targetTensors = [executable targetTensors];
    NSUInteger inputs = feedTensors.count;
    NSUInteger outputs = targetTensors.count;
    // Deserialized packages can expose their tensor signature only through Metal library reflection.
    const BOOL reflectedSignature = !inputs || !outputs;
    if (reflectedSignature && nativeBindings.count <= GARNET_MTL4_ML_MAX_TENSORS) {
        nativeBindings = [nativeBindings sortedArrayUsingComparator:^NSComparisonResult(id<MTLBinding> a, id<MTLBinding> b) {
            if (a.index < b.index) return NSOrderedAscending;
            if (a.index > b.index) return NSOrderedDescending;
            return NSOrderedSame;
        }];
        inputs = outputs = 0u;
        for (id<MTLBinding> binding in nativeBindings) {
            if (binding.type != MTLBindingTypeTensor || binding.index != inputs + outputs)
                return rdna4_ml_error(error, @"Invalid ML library tensor binding index or type");
            if (binding.access == MTLBindingAccessReadOnly && !outputs)
                ++inputs;
            else if (binding.access == MTLBindingAccessWriteOnly)
                ++outputs;
            else
                return rdna4_ml_error(error, @"Invalid ML library tensor binding access or order");
        }
    }
    if (!inputs || !outputs || inputs > GARNET_MTL4_ML_MAX_TENSORS ||
        outputs > GARNET_MTL4_ML_MAX_TENSORS - inputs)
        return rdna4_ml_error(error, @"Unsupported ML graph feed/target tensor count");

    const uint32_t feedCount = (uint32_t)inputs;
    const uint32_t targetCount = (uint32_t)outputs;

    // Reject inputDimensions specified for out-of-range buffer indices (>= feedCount).
    for (NSUInteger idx = feedCount; idx < RDNA4MTL4_MAX_BUFFERS; ++idx) {
        if ([descriptor inputDimensionsAtBufferIndex:(NSInteger)idx])
            return rdna4_ml_error(error, @"inputDimensions set at out-of-range buffer index");
    }

    garnet_mtl4_ml_tensor_spec_t specs[GARNET_MTL4_ML_MAX_TENSORS];
    memset(specs, 0, sizeof(specs));
    NSMutableArray *inputShapedTypes = [NSMutableArray arrayWithCapacity:feedCount];

    for (uint32_t i = 0u; i < feedCount; ++i) {
        uint32_t gRank = 0u, gDtype = 0u;
        int64_t gShape[RDNA4_TENSOR_MAX_RANK] = {0};
        if (reflectedSignature) {
            id<MTLTensorBinding> binding = (id<MTLTensorBinding>)nativeBindings[i];
            MTLTensorExtents *extents = binding.dimensions;
            if (!extents || extents.rank > RDNA4_TENSOR_MAX_RANK ||
                !garnet_mtl4_ml_mtl_to_mps_dtype((uint32_t)binding.tensorDataType, &gDtype, NULL))
                return rdna4_ml_error(error, @"Invalid ML library input tensor metadata");
            gRank = (uint32_t)extents.rank;
            for (uint32_t dim = 0u; dim < gRank; ++dim)
                gShape[dim] = [extents extentAtDimensionIndex:gRank - 1u - dim];
        } else if (!rdna4_ml_extract_mps_shape(feedTensors[i], &gRank, gShape, &gDtype)) {
            return rdna4_ml_error(error, @"Invalid MPSGraph feed tensor metadata");
        }

        MTLTensorExtents *ovExtents = [descriptor inputDimensionsAtBufferIndex:(NSInteger)i];
        int64_t ovVals[RDNA4_TENSOR_MAX_RANK] = {0};
        uint32_t ovRank = 0u;
        if (ovExtents) {
            if (ovExtents.rank > RDNA4_TENSOR_MAX_RANK)
                return rdna4_ml_error(error, @"Input tensor override rank exceeds limit");
            ovRank = (uint32_t)ovExtents.rank;
            for (uint32_t d = 0u; d < ovRank; ++d) ovVals[d] = [ovExtents extentAtDimensionIndex:d];
        }

        const garnet_mtl4_ml_status_t st = garnet_mtl4_ml_build_spec(
            gRank, gShape, gDtype, ovExtents != nil, ovRank, ovVals, i, false, &specs[i]);
        if (st != GARNET_MTL4_ML_OK) {
            return rdna4_ml_error(error,
                [NSString stringWithFormat:@"Input tensor %u validation failed: %s", i, garnet_mtl4_ml_status_str(st)]);
        }

        NSArray<NSNumber *> *mpsShape = rdna4_ml_shape_array(specs[i].rank, specs[i].mps_shape);
        id shaped = [(id<RDNA4MPSGraphProxy>)[rt->mpsGraphShapedType alloc]
            initWithShape:mpsShape dataType:specs[i].mps_data_type];
        if (!shaped) return rdna4_ml_error(error, @"Failed to construct MPSGraphShapedType for input");
        [inputShapedTypes addObject:shaped];
    }

    // Specialize executable for GarnetDevice and resolved input shapes.
    NSArray *inferredOutputs = nil;
    @try {
        if ([executable respondsToSelector:@selector(specializeWithDevice:inputTypes:compilationDescriptor:)])
            [executable specializeWithDevice:graphDevice inputTypes:inputShapedTypes compilationDescriptor:compDesc];
        if ([executable respondsToSelector:@selector(getOutputTypesWithMPSGraphDevice:inputTypes:compilationDescriptor:)]) {
            inferredOutputs = [executable getOutputTypesWithMPSGraphDevice:graphDevice
                                                                inputTypes:inputShapedTypes
                                                     compilationDescriptor:compDesc];
        } else if ([executable respondsToSelector:@selector(getOutputTypesWithDevice:inputTypes:compilationDescriptor:)]) {
            inferredOutputs = [executable getOutputTypesWithDevice:graphDevice
                                                        inputTypes:inputShapedTypes
                                             compilationDescriptor:compDesc];
        }
    } @catch (NSException *ex) {
        return rdna4_ml_error(error,
            [NSString stringWithFormat:@"Failed to specialize MPSGraphExecutable: %@", ex.reason ?: ex.name]);
    }

    NSArray *outputMeta = inferredOutputs.count == targetCount ? inferredOutputs : targetTensors;
    if (outputMeta.count != targetCount)
        return rdna4_ml_error(error, @"MPSGraph did not return the reflected output tensor count");
    for (uint32_t k = 0u; k < targetCount; ++k) {
        uint32_t oRank = 0u, oDtype = 0u;
        int64_t oShape[RDNA4_TENSOR_MAX_RANK] = {0};
        if (!rdna4_ml_extract_mps_shape(outputMeta[k], &oRank, oShape, &oDtype))
            return rdna4_ml_error(error, @"Invalid MPSGraph output tensor metadata");
        const uint32_t slotIndex = feedCount + k;
        const garnet_mtl4_ml_status_t st = garnet_mtl4_ml_build_spec(
            oRank, oShape, oDtype, false, 0u, NULL, slotIndex, true, &specs[slotIndex]);
        if (st != GARNET_MTL4_ML_OK) {
            return rdna4_ml_error(error,
                [NSString stringWithFormat:@"Output tensor %u validation failed: %s", k, garnet_mtl4_ml_status_str(st)]);
        }
    }

    // Build reflection bindings (inputs 0..feedCount-1 read-only, outputs feedCount..total-1 write-only).
    const uint32_t total = feedCount + targetCount;
    NSMutableArray<id<MTLBinding>> *bindings = [NSMutableArray arrayWithCapacity:total];
    for (uint32_t i = 0u; i < total; ++i) {
        NSString *bName = nil;
        if (nativeBindings && i < nativeBindings.count && nativeBindings[i].name.length)
            bName = nativeBindings[i].name;
        if (!bName) {
            bName = specs[i].is_output
                ? [NSString stringWithFormat:@"output_%u", i - feedCount]
                : [NSString stringWithFormat:@"input_%u", i];
        }
        [bindings addObject:[[RDNA4MTL4TensorBinding alloc] initWithName:bName spec:&specs[i]]];
    }
    MTL4MachineLearningPipelineReflection *reflection = rdna4_ml_make_reflection(bindings);

    return [[RDNA4MTL4MachineLearningPipelineState alloc] initWithDevice:device
                                                                  label:descriptor.label
                                                             executable:executable
                                                             reflection:reflection
                                                                  specs:specs
                                                              feedCount:feedCount
                                                            targetCount:targetCount];
}

// ---- RDNA4MTL4MachineLearningCommandEncoder ----

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4MachineLearningCommandEncoder : NSObject <MTL4MachineLearningCommandEncoder>
@property (nullable, copy, atomic) NSString *label;
@property (nullable, readonly, nonatomic) id<MTL4CommandBuffer> commandBuffer;
- (nullable instancetype)initWithOwner:(id<RDNA4MTL4EncoderOwner>)owner recording:(RDNA4CommandBuffer *)recording;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
@implementation RDNA4MTL4MachineLearningCommandEncoder {
    __weak id<RDNA4MTL4EncoderOwner> _owner;
    RDNA4CommandBuffer *_recording;
    RDNA4MTL4MachineLearningPipelineState *_pipeline;
    RDNA4MTL4ArgumentTable *_table;
    BOOL _ended;
}

- (nullable instancetype)initWithOwner:(id<RDNA4MTL4EncoderOwner>)owner recording:(RDNA4CommandBuffer *)recording {
    if (!owner || !recording || !(self = [super init])) return nil;
    _owner = owner;
    _recording = recording;
    return self;
}

- (nullable id<MTL4CommandBuffer>)commandBuffer { return _owner; }

- (void)rdna4CheckEncoding {
    if (_ended || !_owner || !_recording)
        [NSException raise:NSInternalInconsistencyException format:@"Metal 4 machine learning encoder has ended"];
}

- (void)pushDebugGroup:(NSString *)string {
    (void)string;
    [self rdna4CheckEncoding];
}

- (void)popDebugGroup {
    [self rdna4CheckEncoding];
}

- (void)insertDebugSignpost:(NSString *)string {
    (void)string;
    [self rdna4CheckEncoding];
}

- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before
                visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self rdna4CheckEncoding];
    VkPipelineStageFlags2 optional = 0;
    if (RDNA4R.objectShader) optional |= VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
    if (RDNA4R.meshShader) optional |= VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
    if (RDNA4R.accelStruct) optional |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    VkMemoryBarrier2 barrier;
    if (!rdna4mtl4_barrier(after, before, visibility, optional, &barrier))
        [NSException raise:NSInvalidArgumentException format:@"Invalid or unavailable Metal 4 barrier stages"];
    const VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    };
    RDNA4R.cmdPipelineBarrier2([_recording vk], &dependency);
}

- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before
              visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}

- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before
         visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}

- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages {
    [self barrierAfterEncoderStages:stages beforeEncoderStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
    [_recording rdna4UpdateFence:fence];
}

- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages {
    [self barrierAfterEncoderStages:MTLStageAll beforeEncoderStages:stages visibilityOptions:MTL4VisibilityOptionDevice];
    [_recording rdna4WaitForFence:fence];
}

- (void)setPipelineState:(id<MTL4MachineLearningPipelineState>)pipelineState {
    [self rdna4CheckEncoding];
    if (!pipelineState || ![pipelineState isKindOfClass:RDNA4MTL4MachineLearningPipelineState.class] ||
        pipelineState.device != _recording.device)
        [NSException raise:NSInvalidArgumentException format:@"Incompatible Metal 4 machine learning pipeline state"];
    _pipeline = (RDNA4MTL4MachineLearningPipelineState *)pipelineState;
}

- (void)setArgumentTable:(nullable id<MTL4ArgumentTable>)argumentTable {
    [self rdna4CheckEncoding];
    if (argumentTable && (![argumentTable isKindOfClass:RDNA4MTL4ArgumentTable.class] ||
                          argumentTable.device != _recording.device))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 argument table belongs to a different device"];
    _table = (RDNA4MTL4ArgumentTable *)argumentTable;
}

- (void)dispatchNetworkWithIntermediatesHeap:(id<MTLHeap>)heap {
    [self rdna4CheckEncoding];
    if (!_pipeline)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 ML dispatch requires a bound pipeline state"];
    if (!_table)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 ML dispatch requires a bound argument table"];
    if (heap) {
        if (heap.device != _recording.device || heap.size < _pipeline.intermediatesHeapSize)
            [NSException raise:NSInvalidArgumentException format:@"Incompatible or undersized ML intermediates heap"];
    } else if (_pipeline.intermediatesHeapSize > 0u) {
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 ML dispatch requires a non-nil intermediates heap"];
    }

    const RDNA4MLRuntime *rt = rdna4_ml_runtime();
    if (!rt->ready)
        [NSException raise:NSInternalInconsistencyException format:@"MetalPerformanceShadersGraph runtime is unavailable"];

    const uint32_t feedCount = [_pipeline rdna4FeedCount];
    const uint32_t targetCount = [_pipeline rdna4TargetCount];
    const uint32_t total = feedCount + targetCount;
    const garnet_mtl4_ml_tensor_spec_t *specs = [_pipeline rdna4Specs];

    const rdna4mtl4_arguments args = [_table rdna4Snapshot];
    garnet_mtl4_ml_bound_tensor_t bound[GARNET_MTL4_ML_MAX_TENSORS];
    memset(bound, 0, sizeof(bound));
    RDNA4Buffer *backings[GARNET_MTL4_ML_MAX_TENSORS];
    for (uint32_t i = 0u; i < total; ++i) backings[i] = nil;

    for (uint32_t i = 0u; i < total; ++i) {
        rdna4mtl4_binding slot = {0};
        if (!rdna4mtl4_argument_read(&args, RDNA4MTL4_BUFFER_RESOURCE, specs[i].buffer_index, &slot) ||
            slot.kind != RDNA4MTL4_BUFFER_RESOURCE || !slot.value)
            [NSException raise:NSInvalidArgumentException
                        format:@"Metal 4 ML dispatch missing tensor binding at buffer index %u", specs[i].buffer_index];

        RDNA4Buffer *backing = nil;
        garnet_mtl4_ml_tensor_info_t info;
        if (!rdna4_mtl4_lookup_tensor_ml_info(_recording.device, slot.value, &backing, &info) || !backing)
            [NSException raise:NSInvalidArgumentException
                        format:@"Metal 4 ML dispatch invalid or aliasable tensor at buffer index %u", specs[i].buffer_index];

        backings[i] = backing;
        bound[i].backing_id = (uint64_t)(uintptr_t)(__bridge void *)backing;
        bound[i].backing_length = [backing length];
        bound[i].info = info;
    }

    const garnet_mtl4_ml_status_t valSt = garnet_mtl4_ml_validate_dispatch(specs, total, &args, bound);
    if (valSt != GARNET_MTL4_ML_OK) {
        [NSException raise:NSInvalidArgumentException
                    format:@"Metal 4 ML dispatch validation failed: %s", garnet_mtl4_ml_status_str(valSt)];
    }

    NSMutableArray *inputs = [NSMutableArray arrayWithCapacity:feedCount];
    NSMutableArray *results = [NSMutableArray arrayWithCapacity:targetCount];
    for (uint32_t i = 0u; i < total; ++i) {
        NSArray<NSNumber *> *mpsShape = rdna4_ml_shape_array(specs[i].rank, specs[i].mps_shape);
        id td = nil;
        if (bound[i].info.buffer_offset == 0u) {
            td = [(id<RDNA4MPSGraphProxy>)[rt->mpsGraphTensorData alloc]
                initWithMTLBuffer:(id<MTLBuffer>)backings[i]
                            shape:mpsShape
                         dataType:specs[i].mps_data_type];
        } else {
            id ndDesc = [(Class<RDNA4MPSGraphProxy>)rt->mpsNDArrayDescriptor
                descriptorWithDataType:specs[i].mps_data_type shape:mpsShape];
            id ndArr = ndDesc ? [(id<RDNA4MPSGraphProxy>)[rt->mpsNDArray alloc]
                initWithBuffer:(id<MTLBuffer>)backings[i]
                        offset:(NSUInteger)bound[i].info.buffer_offset
                    descriptor:ndDesc] : nil;
            if (ndArr) {
                td = [(id<RDNA4MPSGraphProxy>)[rt->mpsGraphTensorData alloc] initWithMPSNDArray:ndArr];
            }
        }
        if (!td)
            [NSException raise:NSInternalInconsistencyException
                        format:@"Failed to wrap tensor at buffer index %u as MPSGraphTensorData", specs[i].buffer_index];
        if (specs[i].is_output) [results addObject:td];
        else [inputs addObject:td];
    }

    // Order prior Metal 4 GPU writes before MPSGraph execution on the same recording VkCommandBuffer.
    rdna4_full_barrier([_recording vk]);

    id mpsCB = [(Class<RDNA4MPSGraphProxy>)rt->mpsCommandBuffer
        commandBufferWithCommandBuffer:(id<MTLCommandBuffer>)_recording];
    if (!mpsCB)
        [NSException raise:NSInternalInconsistencyException format:@"Failed to create MPSCommandBuffer wrapper"];

    id execDesc = [rt->mpsGraphExecDescriptor new];
    NSArray *encodedResults = nil;
    @try {
        encodedResults = [[_pipeline rdna4Executable] encodeToCommandBuffer:mpsCB
                                                                inputsArray:inputs
                                                               resultsArray:results
                                                        executionDescriptor:execDesc];
    } @catch (NSException *ex) {
        [_recording rdna4Fail:[NSString stringWithFormat:@"MPSGraphExecutable encode failed: %@", ex.reason ?: ex.name]];
        [NSException raise:NSInternalInconsistencyException
                    format:@"Metal 4 ML network encoding failed: %@", ex.reason ?: ex.name];
    }

    if (!encodedResults || encodedResults.count != targetCount) {
        [_recording rdna4Fail:@"MPSGraphExecutable returned mismatched output tensor count"];
        [NSException raise:NSInternalInconsistencyException
                    format:@"Metal 4 ML network returned invalid output count"];
    }

    // Zero-copy fast path: MPSGraph writes directly into results[k]. If MPSGraph materialized a
    // distinct output tensor data object, export it back into the caller's output tensor storage.
    for (uint32_t k = 0u; k < targetCount; ++k) {
        id<RDNA4MPSGraphProxy> retTD = encodedResults[k];
        if (retTD == results[k]) continue;
        const uint32_t idx = feedCount + k;
        id<RDNA4MPSGraphProxy> retND = [retTD respondsToSelector:@selector(mpsndarray)] ? [retTD mpsndarray] : nil;
        if (!retND || ![retND respondsToSelector:@selector(exportDataWithCommandBuffer:toBuffer:destinationDataType:offset:rowStrides:)]) {
            [_recording rdna4Fail:@"MPSGraphExecutable output could not be exported to target tensor"];
            [NSException raise:NSInternalInconsistencyException
                        format:@"Metal 4 ML output tensor export unavailable"];
        }
        [retND exportDataWithCommandBuffer:(id<MTLCommandBuffer>)mpsCB
                                  toBuffer:(id<MTLBuffer>)backings[idx]
                       destinationDataType:specs[idx].mps_data_type
                                    offset:(NSUInteger)bound[idx].info.buffer_offset
                                rowStrides:NULL];
    }

    // Order MPSGraph writes before subsequent Metal 4 encoders and host readback.
    rdna4_full_barrier([_recording vk]);

    [_recording rdna4Retain:_pipeline];
    [_recording rdna4Retain:mpsCB];
    [_recording rdna4Retain:inputs];
    [_recording rdna4Retain:results];
    [_recording rdna4Retain:encodedResults];
    if (heap) [_recording rdna4Retain:heap];
}

- (void)endEncoding {
    [self rdna4CheckEncoding];
    _ended = YES;
    [_owner rdna4EncoderEnded:self];
    _recording = nil;
    _pipeline = nil;
    _table = nil;
}
@end
#pragma clang diagnostic pop

GARNET_INTERNAL id<MTL4MachineLearningCommandEncoder> _Nullable rdna4_mtl4_ml_encoder(
    id<RDNA4MTL4EncoderOwner> owner, RDNA4CommandBuffer *recording) API_AVAILABLE(macos(26.0)) {
    return [[RDNA4MTL4MachineLearningCommandEncoder alloc] initWithOwner:owner recording:recording];
}

NS_ASSUME_NONNULL_END
#endif
