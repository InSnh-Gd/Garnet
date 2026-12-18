/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_mtl4.mm - Pure-native Metal 4 core implementation over
 * gm_native_mtl4.*, gm_native_ai_wmma.*, and NativeComputeRunner (MES 12.1 UMQ).
 */
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_compiler.h"

#include "gm_native_mtl_apps_state.h"

#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

static constexpr uint64_t kDefaultAllocatorBytes = 4ull * 1024ull * 1024ull; /* 4 MiB ring */
static constexpr uint64_t kMaxArgTableBindings   = gm::native::kNativeMtl4MaxBindings;

static std::atomic<uint64_t> g_nextTensorResourceID{0x100000000ull};
static std::mutex g_tensorRegistryMutex;
static std::unordered_map<uint64_t, __weak GarnetNativeTensor *> g_tensorRegistry;

static uint64_t register_tensor(GarnetNativeTensor *tensor) {
    const uint64_t rid = g_nextTensorResourceID.fetch_add(1ull, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_tensorRegistryMutex);
    g_tensorRegistry[rid] = tensor;
    return rid;
}

static GarnetNativeTensor * _Nullable lookup_tensor(uint64_t rid) {
    std::lock_guard<std::mutex> lock(g_tensorRegistryMutex);
    auto it = g_tensorRegistry.find(rid);
    if (it == g_tensorRegistry.end()) {
        return nil;
    }
    GarnetNativeTensor *t = it->second;
    if (!t) {
        g_tensorRegistry.erase(it);
    }
    return t;
}

static NSInteger get_int_prop(id obj, const char *selName, NSInteger fallback = 0) {
    if (!obj) return fallback;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return fallback;
    return ((NSInteger (*)(id, SEL))objc_msgSend)(obj, s);
}

static NSUInteger get_uint_prop(id obj, const char *selName, NSUInteger fallback = 0) {
    if (!obj) return fallback;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return fallback;
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(obj, s);
}

static id _Nullable get_obj_prop(id obj, const char *selName) {
    if (!obj) return nil;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(obj, s);
}

static NSInteger get_extent_value(id extentsObj, NSUInteger dimIndex) {
    if (!extentsObj) return 0;
    SEL s = sel_registerName("extentAtDimensionIndex:");
    if ([extentsObj respondsToSelector:s]) {
        return ((NSInteger (*)(id, SEL, NSUInteger))objc_msgSend)(extentsObj, s, dimIndex);
    }
    SEL s2 = sel_registerName("objectAtIndexedSubscript:");
    if ([extentsObj respondsToSelector:s2]) {
        id n = ((id (*)(id, SEL, NSUInteger))objc_msgSend)(extentsObj, s2, dimIndex);
        if ([n isKindOfClass:[NSNumber class]]) {
            return static_cast<NSNumber *>(n).integerValue;
        }
    }
    return 0;
}

static BOOL parse_tensor_descriptor(id descriptor,
                                    uint64_t baseGpuVA,
                                    uint64_t bufferBytes,
                                    uint64_t offsetBytes,
                                    gm::native::NativeTensorGpuDescriptor &outDesc,
                                    NSInteger &outDataType,
                                    NSUInteger &outUsage,
                                    std::string &outError) {
    if (!descriptor) {
        outError = "MTLTensorDescriptor is nil";
        return NO;
    }
    outDataType = get_int_prop(descriptor, "dataType", 0);
    outUsage = get_uint_prop(descriptor, "usage", 0);
    id dimsObj = get_obj_prop(descriptor, "dimensions");
    if (!dimsObj) {
        outError = "MTLTensorDescriptor.dimensions is nil";
        return NO;
    }
    const NSUInteger rank = get_uint_prop(dimsObj, "rank", 0);
    if (rank == 0 || rank > gm::native::kNativeMtl4TensorMaxRank) {
        outError = "MTLTensorDescriptor rank must be in [1, 16]";
        return NO;
    }

    gm::native::mtl::Mtl4TensorCreateInput in{};
    in.rank = static_cast<uint32_t>(rank);
    in.mtl_data_type = static_cast<int64_t>(outDataType);
    in.base_gpu_va = baseGpuVA;
    in.buffer_bytes = bufferBytes;
    in.offset_bytes = offsetBytes;

    for (NSUInteger i = 0; i < rank; ++i) {
        const NSInteger ext = get_extent_value(dimsObj, i);
        if (ext <= 0) {
            outError = "MTLTensorDescriptor extent must be > 0";
            return NO;
        }
        in.extents[i] = static_cast<uint64_t>(ext);
    }

    id stridesObj = get_obj_prop(descriptor, "strides");
    if (stridesObj) {
        const NSUInteger sRank = get_uint_prop(stridesObj, "rank", 0);
        if (sRank != rank) {
            outError = "MTLTensorDescriptor strides rank must match dimensions rank";
            return NO;
        }
        in.has_strides = true;
        for (NSUInteger i = 0; i < rank; ++i) {
            const NSInteger st = get_extent_value(stridesObj, i);
            if (st <= 0) {
                outError = "MTLTensorDescriptor stride must be > 0";
                return NO;
            }
            in.elem_strides[i] = static_cast<uint64_t>(st);
        }
    }

    uint64_t effOff = 0ull;
    if (!gm::native::mtl::validate_mtl4_tensor_create(in, outDesc, effOff, outError)) {
        return NO;
    }
    return YES;
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4CommitFeedback (hidden)
 * ------------------------------------------------------------------------- */

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4CommitFeedback : NSObject
@property (nonatomic, readonly, nullable) NSError *error;
@property (nonatomic, readonly) CFTimeInterval GPUStartTime;
@property (nonatomic, readonly) CFTimeInterval GPUEndTime;
- (instancetype)initWithError:(nullable NSError *)error
                    startTime:(CFTimeInterval)startTime
                      endTime:(CFTimeInterval)endTime;
@end

@implementation GarnetNativeMTL4CommitFeedback
- (instancetype)initWithError:(nullable NSError *)error
                    startTime:(CFTimeInterval)startTime
                      endTime:(CFTimeInterval)endTime {
    self = [super init];
    if (self) {
        _error = error;
        _GPUStartTime = startTime;
        _GPUEndTime = endTime;
    }
    return self;
}
@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4ComputePipelineState (hidden)
 * ------------------------------------------------------------------------- */

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4ComputePipelineState : NSObject
@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property (nonatomic, readonly) NSUInteger threadExecutionWidth;
@property (nonatomic, readonly) NSUInteger staticThreadgroupMemoryLength;
@property (nonatomic, readonly) BOOL isWmmaGemm;
@property (nonatomic, readonly, copy, nullable) NSString *label;

- (instancetype)initWithWrappedPipeline:(GarnetNativeComputePipelineState *)wrapped;
- (instancetype)initWithWmmaKernel:(const gm::native::NativeCompiledKernel &)kernel
                            device:(GarnetDevice *)device
                             label:(NSString *)label;
- (nullable GarnetNativeComputePipelineState *)gmWrapped;
- (const gm::native::NativeCompiledKernel &)gmWmmaKernel;
- (NSString *)rdna4MatmulPath;
@end

@implementation GarnetNativeMTL4ComputePipelineState {
    GarnetNativeComputePipelineState *_wrapped;
    gm::native::NativeCompiledKernel _wmmaKernel;
    BOOL _isWmmaGemm;
}

- (instancetype)initWithWrappedPipeline:(GarnetNativeComputePipelineState *)wrapped {
    self = [super init];
    if (self) {
        _wrapped = wrapped;
        _device = wrapped.device;
        _isWmmaGemm = NO;
        _label = wrapped.label;
    }
    return self;
}

- (instancetype)initWithWmmaKernel:(const gm::native::NativeCompiledKernel &)kernel
                            device:(GarnetDevice *)device
                             label:(NSString *)label {
    self = [super init];
    if (self) {
        _wmmaKernel = kernel;
        _device = device;
        _isWmmaGemm = YES;
        _label = [label copy];
    }
    return self;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup {
    if (_isWmmaGemm) return 256;
    return _wrapped ? _wrapped.maxTotalThreadsPerThreadgroup : 1024;
}

- (NSUInteger)threadExecutionWidth {
    if (_isWmmaGemm) return _wmmaKernel.wave_size ? _wmmaKernel.wave_size : 32;
    return _wrapped ? _wrapped.threadExecutionWidth : 64;
}

- (NSUInteger)staticThreadgroupMemoryLength {
    if (_isWmmaGemm) return _wmmaKernel.lds_bytes;
    return _wrapped ? _wrapped.staticThreadgroupMemoryLength : 0;
}

- (BOOL)isWmmaGemm {
    return _isWmmaGemm;
}

- (nullable GarnetNativeComputePipelineState *)gmWrapped {
    return _wrapped;
}

- (const gm::native::NativeCompiledKernel &)gmWmmaKernel {
    return _wmmaKernel;
}

- (NSString *)rdna4MatmulPath {
    return _isWmmaGemm ? @"wmma_native_gfx12" : @"air_nir_aco";
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeTensor
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeTensor {
    GarnetNativeBuffer *_buffer;
    NSUInteger _offset;
    NSInteger _dataType;
    NSUInteger _usage;
    gm::native::NativeTensorGpuDescriptor _desc;
    uint64_t _resourceID;
}

- (nullable instancetype)initWithBuffer:(GarnetNativeBuffer *)buffer
                                 offset:(NSUInteger)offset
                             descriptor:(id)descriptor
                                  error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;
    if (!buffer) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"tensor backing buffer is nil");
        }
        return nil;
    }

    std::string err;
    if (!parse_tensor_descriptor(descriptor,
                                 [buffer gmBaseGpuVA],
                                 static_cast<uint64_t>(buffer.length),
                                 static_cast<uint64_t>(offset),
                                 _desc,
                                 _dataType,
                                 _usage,
                                 err)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    _buffer = buffer;
    _offset = offset;
    _resourceID = register_tensor(self);
    return self;
}

- (void)dealloc {
    std::lock_guard<std::mutex> lock(g_tensorRegistryMutex);
    g_tensorRegistry.erase(_resourceID);
}

- (nullable GarnetNativeBuffer *)buffer { return _buffer; }
- (NSUInteger)offset { return _offset; }
- (NSInteger)dataType { return _dataType; }
- (NSUInteger)usage { return _usage; }
- (NSUInteger)rank { return _desc.rank; }
- (uint64_t)gpuAddress { return _desc.address; }

- (MTLResourceID)gpuResourceID {
    MTLResourceID rid{};
    rid._impl = _resourceID;
    return rid;
}

- (const gm::native::NativeTensorGpuDescriptor &)gmTensorDescriptor {
    return _desc;
}

- (NSUInteger)gmExtentAtDimension:(NSUInteger)dim {
    return (dim < _desc.rank) ? static_cast<NSUInteger>(_desc.extents[dim]) : 0;
}

- (NSUInteger)gmStrideElementsAtDimension:(NSUInteger)dim {
    if (dim >= _desc.rank || _desc.element_bytes == 0u) return 0;
    return static_cast<NSUInteger>(_desc.byte_strides[dim] / _desc.element_bytes);
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4ArgumentTable
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4ArgumentTable {
    gm::native::NativeMtl4ArgumentTable _table;
    uint64_t _texIDs[gm::native::kNativeMtl4MaxBindings];
    uint64_t _sampIDs[gm::native::kNativeMtl4MaxBindings];
    GarnetNativeTensor *_tensors[gm::native::kNativeMtl4MaxBindings];
}

- (instancetype)initWithDevice:(GarnetDevice *)device {
    self = [super init];
    if (self) {
        _device = device;
        std::memset(_texIDs, 0, sizeof(_texIDs));
        std::memset(_sampIDs, 0, sizeof(_sampIDs));
    }
    return self;
}

- (void)setAddress:(uint64_t)gpuAddress atIndex:(NSUInteger)bindingIndex {
    if (bindingIndex >= kMaxArgTableBindings) return;
    _table.set_address(static_cast<uint32_t>(bindingIndex), gpuAddress);
    _tensors[bindingIndex] = nil;
}

- (void)setResource:(MTLResourceID)resourceID atBufferIndex:(NSUInteger)bindingIndex {
    if (bindingIndex >= kMaxArgTableBindings) return;
    GarnetNativeTensor *t = lookup_tensor(resourceID._impl);
    if (t) {
        _tensors[bindingIndex] = t;
        _table.set_address(static_cast<uint32_t>(bindingIndex), t.gpuAddress);
    } else {
        _tensors[bindingIndex] = nil;
        _table.set_address(static_cast<uint32_t>(bindingIndex), resourceID._impl);
    }
}

- (void)setTexture:(MTLResourceID)resourceID atIndex:(NSUInteger)bindingIndex {
    if (bindingIndex >= kMaxArgTableBindings) return;
    _texIDs[bindingIndex] = resourceID._impl;
}

- (void)setSamplerState:(MTLResourceID)resourceID atIndex:(NSUInteger)bindingIndex {
    if (bindingIndex >= kMaxArgTableBindings) return;
    _sampIDs[bindingIndex] = resourceID._impl;
}

- (const gm::native::NativeMtl4ArgumentTable &)gmTable { return _table; }

- (uint64_t)gmTextureIDAtIndex:(NSUInteger)bindingIndex {
    return (bindingIndex < kMaxArgTableBindings) ? _texIDs[bindingIndex] : 0ull;
}

- (uint64_t)gmSamplerIDAtIndex:(NSUInteger)bindingIndex {
    return (bindingIndex < kMaxArgTableBindings) ? _sampIDs[bindingIndex] : 0ull;
}

- (nullable GarnetNativeTensor *)gmTensorAtIndex:(NSUInteger)bindingIndex {
    return (bindingIndex < kMaxArgTableBindings) ? _tensors[bindingIndex] : nil;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4CommandAllocator
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4CommandAllocator {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
    gm::native::NativeMtl4CommandAllocator _alloc;
    std::mutex _mutex;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                        capacityBytes:(uint64_t)capacityBytes
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;
    if (!core) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"device core null");
        return nil;
    }

    const uint64_t cap = capacityBytes ? capacityBytes : kDefaultAllocatorBytes;
    std::string err;
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized() ||
            !core->runner->alloc_buffer(cap, false, _bo, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"MTL4CommandAllocator alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
    }
    if (!_alloc.init(_bo.gpu_va, _bo.size)) {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        core->runner->free_buffer(_bo);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"NativeMtl4CommandAllocator init failed");
        }
        return nil;
    }
    _core = std::move(core);
    _device = device;
    return self;
}

- (void)dealloc {
    if (_core && _bo.gpu_va != 0ull) {
        std::lock_guard<std::mutex> lock(_core->runnerMutex);
        if (_core->runner) _core->runner->free_buffer(_bo);
    }
}

- (uint64_t)allocatedSize {
    std::lock_guard<std::mutex> lock(_mutex);
    return _alloc.capacity_bytes();
}

- (uint64_t)gmUsedBytes {
    std::lock_guard<std::mutex> lock(_mutex);
    return _alloc.used_bytes();
}

- (void)reset {
    std::lock_guard<std::mutex> lock(_mutex);
    _alloc.reset();
}

- (BOOL)gmAllocateBytes:(const void *)bytes
                 length:(uint64_t)length
              alignment:(uint64_t)alignment
               outGpuVA:(uint64_t &)outGpuVA
                  error:(NSError * _Nullable * _Nullable)error {
    outGpuVA = 0ull;
    std::lock_guard<std::mutex> lock(_mutex);
    uint64_t off = 0ull;
    if (!_alloc.allocate(length, alignment, outGpuVA, off)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, @"MTL4CommandAllocator ring exhausted");
        }
        return NO;
    }
    if (bytes && _bo.cpu) {
        std::memcpy(static_cast<uint8_t *>(_bo.cpu) + off, bytes, static_cast<size_t>(length));
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
    return YES;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4CounterHeap
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4CounterHeap {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
    NSUInteger _count;
    NSUInteger _type;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;
    if (!core || !descriptor) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid counter heap descriptor");
        return nil;
    }

    gm::native::mtl::Mtl4CounterHeapSpec spec{};
    spec.type = static_cast<uint64_t>(get_uint_prop(descriptor, "type", 0));
    spec.count = static_cast<uint64_t>(get_uint_prop(descriptor, "count", 0));

    uint64_t byteSize = 0ull;
    std::string err;
    if (!gm::native::mtl::validate_mtl4_counter_heap(spec, byteSize, err)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                1, [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized() ||
            !core->runner->alloc_buffer(byteSize, false, _bo, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"counter heap alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
    }
    if (_bo.cpu) {
        std::memset(_bo.cpu, 0, static_cast<size_t>(byteSize));
    }

    _core = std::move(core);
    _device = device;
    _count = static_cast<NSUInteger>(spec.count);
    _type = static_cast<NSUInteger>(spec.type);
    return self;
}

- (void)dealloc {
    if (_core && _bo.gpu_va != 0ull) {
        std::lock_guard<std::mutex> lock(_core->runnerMutex);
        if (_core->runner) _core->runner->free_buffer(_bo);
    }
}

- (NSUInteger)count { return _count; }
- (NSUInteger)type { return _type; }

- (void)invalidateCounterRange:(NSRange)range {
    if (!_bo.cpu || range.location >= _count) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, _count - range.location);
    std::memset(static_cast<uint64_t *>(_bo.cpu) + range.location, 0, n * sizeof(uint64_t));
}

- (nullable NSData *)resolveCounterRange:(NSRange)range {
    if (!_bo.cpu || range.location >= _count || range.length == 0) return nil;
    const NSUInteger n = std::min<NSUInteger>(range.length, _count - range.location);
    return [NSData dataWithBytes:(static_cast<const uint64_t *>(_bo.cpu) + range.location)
                          length:(n * sizeof(uint64_t))];
}

- (void)gmWriteTimestampValue:(uint64_t)ts atIndex:(NSUInteger)index {
    if (!_bo.cpu || index >= _count) return;
    static_cast<uint64_t *>(_bo.cpu)[index] = ts;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4Compiler
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4Compiler {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device {
    self = [super init];
    if (self) {
        _core = std::move(core);
        _device = device;
    }
    return self;
}

- (nullable id)newLibraryWithDescriptor:(id)descriptor
                                  error:(NSError * _Nullable * _Nullable)error {
    GarnetDevice *dev = self.device;
    if (!dev || !descriptor) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid MTL4LibraryDescriptor");
        return nil;
    }
    id source = get_obj_prop(descriptor, "source");
    id opts = get_obj_prop(descriptor, "options");
    if ([source isKindOfClass:[NSString class]]) {
        return [dev newLibraryWithSource:static_cast<NSString *>(source)
                                 options:opts
                                   error:error];
    }
    id url = get_obj_prop(descriptor, "URL");
    if ([url isKindOfClass:[NSURL class]]) {
        return [dev newLibraryWithURL:static_cast<NSURL *>(url) error:error];
    }
    if (error) {
        *error = gm::native::mtl::make_native_objc_error(
            5, @"MTL4LibraryDescriptor missing source or URL");
    }
    return nil;
}

- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor
                                 compilerTaskOptions:(nullable id)compilerTaskOptions
                                               error:(NSError * _Nullable * _Nullable)error {
    return [self newComputePipelineStateWithDescriptor:descriptor
                              dynamicLinkingDescriptor:nil
                                   compilerTaskOptions:compilerTaskOptions
                                                 error:error];
}

- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor
                         dynamicLinkingDescriptor:(nullable id)dynamicLinkingDescriptor
                              compilerTaskOptions:(nullable id)compilerTaskOptions
                                            error:(NSError * _Nullable * _Nullable)error {
    (void)dynamicLinkingDescriptor;
    (void)compilerTaskOptions;
    GarnetDevice *dev = self.device;
    if (!dev || !descriptor) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"invalid MTL4ComputePipelineDescriptor");
        }
        return nil;
    }
    id fnDesc = get_obj_prop(descriptor, "computeFunctionDescriptor");
    if (!fnDesc) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"computeFunctionDescriptor is nil");
        }
        return nil;
    }
    id lib = get_obj_prop(fnDesc, "library");
    id fnName = get_obj_prop(fnDesc, "name");
    if (!lib || ![fnName isKindOfClass:[NSString class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"computeFunctionDescriptor missing library or name");
        }
        return nil;
    }
    id fcVals = get_obj_prop(fnDesc, "constantValues");
    id fn = nil;
    if (fcVals && [lib respondsToSelector:@selector(newFunctionWithName:constantValues:error:)]) {
        fn = [lib newFunctionWithName:static_cast<NSString *>(fnName)
                       constantValues:fcVals
                                error:error];
    } else if ([lib respondsToSelector:@selector(newFunctionWithName:)]) {
        fn = [lib newFunctionWithName:static_cast<NSString *>(fnName)];
    }
    if (!fn) {
        if (error && !*error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"function '%@' not found", fnName]);
        }
        return nil;
    }
    GarnetNativeComputePipelineState *pso =
        [dev newComputePipelineStateWithFunction:fn error:error];
    if (!pso) {
        return nil;
    }
    return [[GarnetNativeMTL4ComputePipelineState alloc] initWithWrappedPipeline:pso];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4ComputeCommandEncoder & GarnetNativeMTL4CommandBuffer
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4ComputeCommandEncoder {
    GarnetNativeMTL4CommandBuffer *_cmdBuf;
    GarnetNativeCommandBuffer *_innerCB;
    GarnetNativeComputeCommandEncoder *_innerCompute;
    GarnetNativeMTL4ComputePipelineState *_pipeline;
    GarnetNativeMTL4ArgumentTable *_argTable;
    GarnetNativeMTL4CommandAllocator *_allocator;
    BOOL _ended;
}

- (instancetype)initWithMTL4CommandBuffer:(GarnetNativeMTL4CommandBuffer *)cmdBuf
                              innerCmdBuf:(GarnetNativeCommandBuffer *)innerCB
                                allocator:(GarnetNativeMTL4CommandAllocator *)allocator
                                   device:(GarnetDevice *)device {
    self = [super init];
    if (self) {
        _cmdBuf = cmdBuf;
        _innerCB = innerCB;
        _allocator = allocator;
        _device = device;
    }
    return self;
}

- (void)setComputePipelineState:(id)pipelineState {
    if (_ended) return;
    if ([pipelineState isKindOfClass:[GarnetNativeMTL4ComputePipelineState class]]) {
        _pipeline = static_cast<GarnetNativeMTL4ComputePipelineState *>(pipelineState);
    } else if ([pipelineState isKindOfClass:[GarnetNativeComputePipelineState class]]) {
        _pipeline = [[GarnetNativeMTL4ComputePipelineState alloc]
            initWithWrappedPipeline:static_cast<GarnetNativeComputePipelineState *>(pipelineState)];
    } else {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"unsupported MTL4 compute pipeline state class")];
    }
}

- (void)setArgumentTable:(nullable id)argumentTable {
    if (_ended) return;
    if (argumentTable && [argumentTable isKindOfClass:[GarnetNativeMTL4ArgumentTable class]]) {
        _argTable = static_cast<GarnetNativeMTL4ArgumentTable *>(argumentTable);
    } else {
        _argTable = nil;
    }
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended || !_pipeline || !_argTable) {
        if (!_ended) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                4, @"MTL4 dispatchThreadgroups missing pipeline or argumentTable")];
        }
        return;
    }

    if (_pipeline.isWmmaGemm) {
        GarnetNativeTensor *tA = [_argTable gmTensorAtIndex:0];
        GarnetNativeTensor *tB = [_argTable gmTensorAtIndex:1];
        GarnetNativeTensor *tC = [_argTable gmTensorAtIndex:2];
        if (!tA || !tB || !tC) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"MTL4 WMMA GEMM requires 3 MTLTensor bindings at argumentTable slots 0, 1, 2")];
            return;
        }
        const auto &dA = [tA gmTensorDescriptor];
        const auto &dB = [tB gmTensorDescriptor];
        const auto &dC = [tC gmTensorDescriptor];
        if (dA.rank != 2u || dB.rank != 2u || dC.rank != 2u) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"MTL4 WMMA GEMM requires rank-2 tensors")];
            return;
        }

        const uint32_t M = static_cast<uint32_t>(dA.extents[0]);
        const uint32_t K = static_cast<uint32_t>(dA.extents[1]);
        const uint32_t N = static_cast<uint32_t>(dB.extents[1]);
        const uint32_t lda = dA.element_bytes ? static_cast<uint32_t>(dA.byte_strides[0] / dA.element_bytes) : K;
        const uint32_t ldb = dB.element_bytes ? static_cast<uint32_t>(dB.byte_strides[0] / dB.element_bytes) : N;
        const uint32_t ldd = dC.element_bytes ? static_cast<uint32_t>(dC.byte_strides[0] / dC.element_bytes) : N;

        gm::native::NativeWmmaPushParams push{};
        push.m = M;
        push.n = N;
        push.k = K;
        push.lda = lda;
        push.ldb = ldb;
        push.ldd = ldd;
        push.tiles_m = static_cast<uint32_t>(threadgroupsPerGrid.height);
        push.tiles_n = static_cast<uint32_t>(threadgroupsPerGrid.width);

        uint64_t pushVA = 0ull;
        NSError *allocErr = nil;
        const BOOL allocOk = _allocator
            ? [_allocator gmAllocateBytes:&push length:sizeof(push) alignment:16ull outGpuVA:pushVA error:&allocErr]
            : [_innerCB gmAllocateTransientBytes:&push length:sizeof(push) outGpuVA:pushVA error:&allocErr];
        if (!allocOk) {
            [_innerCB gmRecordEncodeError:allocErr ?: gm::native::mtl::make_native_objc_error(
                4, @"MTL4 WMMA push parameter allocation failed")];
            return;
        }

        const uint32_t local[3] = {
            static_cast<uint32_t>(threadsPerThreadgroup.width),
            static_cast<uint32_t>(threadsPerThreadgroup.height),
            static_cast<uint32_t>(threadsPerThreadgroup.depth),
        };
        const uint32_t groups[3] = {
            static_cast<uint32_t>(threadgroupsPerGrid.width),
            static_cast<uint32_t>(threadgroupsPerGrid.height),
            static_cast<uint32_t>(threadgroupsPerGrid.depth),
        };
        std::vector<uint64_t> vas = {dA.address, dB.address, dC.address, pushVA};
        std::vector<gm::native::mtl::BindingRef> refs = {
            {dA.address, 0ull, static_cast<uint64_t>(tA.buffer.length)},
            {dB.address, 0ull, static_cast<uint64_t>(tB.buffer.length)},
            {dC.address, 0ull, static_cast<uint64_t>(tC.buffer.length)},
            {pushVA, 0ull, sizeof(push)},
        };
        std::vector<GarnetNativeBuffer *> ret;
        if (tA.buffer) ret.push_back(tA.buffer);
        if (tB.buffer) ret.push_back(tB.buffer);
        if (tC.buffer) ret.push_back(tC.buffer);
        [_innerCB gmAppendPrebuiltKernelDispatch:[_pipeline gmWmmaKernel]
                                           local:local
                                          groups:groups
                                       bufferVAs:vas
                                     bindingRefs:refs
                                 retainedBuffers:ret
                                        usedWmma:YES];
        return;
    }

    GarnetNativeComputePipelineState *wrapped = [_pipeline gmWrapped];
    if (!wrapped) return;
    if (!_innerCompute) {
        _innerCompute = [_innerCB computeCommandEncoder];
    }
    if (!_innerCompute) return;
    [_innerCompute setComputePipelineState:wrapped];
    const auto &tbl = [_argTable gmTable];
    uint32_t mask = tbl.bound_mask();
    for (uint32_t i = 0u; i < gm::native::kNativeMtl4MaxBindings; ++i) {
        if ((mask & (1u << i)) == 0u) continue;
        GarnetNativeTensor *t = [_argTable gmTensorAtIndex:i];
        if (t && t.buffer) {
            [_innerCompute setBuffer:t.buffer offset:t.offset atIndex:i];
        }
    }
    [_innerCompute dispatchThreadgroups:threadgroupsPerGrid threadsPerThreadgroup:threadsPerThreadgroup];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    MTLSize groups = MTLSizeMake(
        (threadsPerGrid.width + threadsPerThreadgroup.width - 1) / threadsPerThreadgroup.width,
        (threadsPerGrid.height + threadsPerThreadgroup.height - 1) / threadsPerThreadgroup.height,
        (threadsPerGrid.depth + threadsPerThreadgroup.depth - 1) / threadsPerThreadgroup.depth);
    [self dispatchThreadgroups:groups threadsPerThreadgroup:threadsPerThreadgroup];
}

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    if (_ended) return;
    if (_innerCompute) {
        [_innerCompute endEncoding];
        _innerCompute = nil;
    }
    GarnetNativeBlitCommandEncoder *blit = [_innerCB blitCommandEncoder];
    [blit copyFromBuffer:sourceBuffer
            sourceOffset:sourceOffset
                toBuffer:destinationBuffer
       destinationOffset:destinationOffset
                    size:size];
    [blit endEncoding];
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value {
    if (_ended) return;
    if (_innerCompute) {
        [_innerCompute endEncoding];
        _innerCompute = nil;
    }
    GarnetNativeBlitCommandEncoder *blit = [_innerCB blitCommandEncoder];
    [blit fillBuffer:buffer range:range value:value];
    [blit endEncoding];
}

- (void)barrierAfterQueueStages:(NSUInteger)afterStages
                    beforeStages:(NSUInteger)beforeStages
               visibilityOptions:(NSUInteger)visibilityOptions {
    (void)afterStages;
    (void)beforeStages;
    (void)visibilityOptions;
    /* NativeComputeRunner inserts exact GFX12 GL2/L0 barriers between dispatches & batches. */
}

- (void)writeTimestampWithGranularity:(NSUInteger)granularity
                             intoHeap:(id)counterHeap
                              atIndex:(NSUInteger)index {
    (void)granularity;
    if (_ended || ![counterHeap isKindOfClass:[GarnetNativeMTL4CounterHeap class]]) return;
    auto *heap = static_cast<GarnetNativeMTL4CounterHeap *>(counterHeap);
    [_innerCB gmAppendExternalBatch:^NSError * _Nullable {
        const uint64_t ns = static_cast<uint64_t>(CACurrentMediaTime() * 1e9);
        [heap gmWriteTimestampValue:ns atIndex:index];
        return nil;
    }];
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_innerCompute) {
        [_innerCompute endEncoding];
        _innerCompute = nil;
    }
}

@end

@implementation GarnetNativeMTL4CommandBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeMTL4CommandAllocator *_allocator;
    GarnetNativeCommandQueue *_backingQueue;
    GarnetNativeCommandBuffer *_innerCB;
    NSUInteger _segmentCount;
    NSError *_lastError;
    uint32_t _lastWmmaCount;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                backingQueue:(GarnetNativeCommandQueue *)queue {
    self = [super init];
    if (self) {
        _core = std::move(core);
        _device = device;
        _backingQueue = queue;
    }
    return self;
}

- (void)beginCommandBufferWithAllocator:(id)allocator {
    [self beginCommandBufferWithAllocator:allocator options:nil];
}

- (void)beginCommandBufferWithAllocator:(id)allocator options:(nullable id)options {
    (void)options;
    if ([allocator isKindOfClass:[GarnetNativeMTL4CommandAllocator class]]) {
        _allocator = static_cast<GarnetNativeMTL4CommandAllocator *>(allocator);
    } else {
        _allocator = nil;
    }
    GarnetDevice *dev = self.device;
    if (dev && _backingQueue) {
        _innerCB = [_backingQueue commandBuffer];
    }
    _segmentCount = 0;
    _lastError = nil;
}

- (nullable id)computeCommandEncoder {
    if (!_innerCB || !self.device) return nil;
    _segmentCount += 1;
    return [[GarnetNativeMTL4ComputeCommandEncoder alloc] initWithMTL4CommandBuffer:self
                                                                        innerCmdBuf:_innerCB
                                                                          allocator:_allocator
                                                                             device:self.device];
}

- (void)useResidencySet:(id)residencySet {
    (void)residencySet;
}

- (void)endCommandBuffer {
    if (_innerCB) {
        _lastWmmaCount = [_innerCB gmWmmaDispatchCount];
    }
}

- (nullable GarnetNativeCommandBuffer *)gmInnerCommandBuffer {
    return _innerCB;
}

- (void)gmSetLastError:(nullable NSError *)error {
    _lastError = error;
}

- (nullable NSError *)error {
    return _lastError ?: _innerCB.error;
}

- (NSString *)rdna4LastQueueFamily {
    return @"umq_gfx12";
}

- (NSUInteger)rdna4LastSegmentCount {
    return _segmentCount;
}

- (uint32_t)gmLastWmmaDispatchCount {
    return _lastWmmaCount;
}

@end

@implementation GarnetNativeMTL4CommandQueue {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeCommandQueue *_backingQueue;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device {
    self = [super init];
    if (self) {
        _core = core;
        _device = device;
        _backingQueue = [[GarnetNativeCommandQueue alloc] initWithCore:core
                                                                device:device
                                                 maxCommandBufferCount:64];
    }
    return self;
}

- (GarnetNativeCommandQueue *)gmBackingQueue {
    return _backingQueue;
}

- (void)commit:(id _Nonnull const * _Nonnull)commandBuffers count:(NSUInteger)count {
    [self commit:commandBuffers count:count options:nil];
}

- (void)commit:(id _Nonnull const * _Nonnull)commandBuffers
         count:(NSUInteger)count
       options:(nullable id)options {
    const CFTimeInterval tStart = CACurrentMediaTime();
    NSError *firstErr = nil;
    for (NSUInteger i = 0; i < count; ++i) {
        id obj = commandBuffers[i];
        if (![obj isKindOfClass:[GarnetNativeMTL4CommandBuffer class]]) continue;
        auto *m4cb = static_cast<GarnetNativeMTL4CommandBuffer *>(obj);
        GarnetNativeCommandBuffer *inner = [m4cb gmInnerCommandBuffer];
        if (!inner) continue;
        [inner commit];
        [inner waitUntilCompleted];
        if (inner.error && !firstErr) {
            firstErr = inner.error;
        }
        [m4cb gmSetLastError:inner.error];
    }
    const CFTimeInterval tEnd = CACurrentMediaTime();

    if (options) {
        GarnetNativeMTL4CommitFeedback *fb =
            [[GarnetNativeMTL4CommitFeedback alloc] initWithError:firstErr
                                                        startTime:tStart
                                                          endTime:tEnd];
        /* Apple macOS 26 MTL4CommitOptions uses commitFeedbackDispatch -> executeBlocksWithCommitFeedback:. */
        SEL dispSel = sel_registerName("commitFeedbackDispatch");
        SEL execSel = sel_registerName("executeBlocksWithCommitFeedback:");
        if ([options respondsToSelector:dispSel]) {
            id disp = ((id (*)(id, SEL))objc_msgSend)(options, dispSel);
            if (disp && [disp respondsToSelector:execSel]) {
                ((void (*)(id, SEL, id))objc_msgSend)(disp, execSel, fb);
            }
        } else {
            SEL fbSel = sel_registerName("feedbackHandlers");
            if ([options respondsToSelector:fbSel]) {
                id arr = ((id (*)(id, SEL))objc_msgSend)(options, fbSel);
                if ([arr isKindOfClass:[NSArray class]]) {
                    for (id block in static_cast<NSArray *>(arr)) {
                        void (^handler)(id) = block;
                        if (handler) handler(fb);
                    }
                }
            }
        }
    }
}

- (void)signalEvent:(id)event value:(uint64_t)value {
    if (!event) return;
    SEL s = sel_registerName("setSignaledValue:");
    if ([event respondsToSelector:s]) {
        ((void (*)(id, SEL, uint64_t))objc_msgSend)(event, s, value);
    }
}

- (void)waitForEvent:(id)event value:(uint64_t)value {
    if (!event) return;
    SEL s = sel_registerName("waitUntilSignaledValue:timeoutMS:");
    if ([event respondsToSelector:s]) {
        ((BOOL (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(event, s, value, 30000ull);
    }
}

- (NSString *)rdna4LastSubmittedQueue {
    return @"umq_gfx12";
}

@end

/* -------------------------------------------------------------------------
 * GarnetDevice (GarnetM5Mtl4) & GarnetNativeBuffer (GarnetM5Mtl4)
 * ------------------------------------------------------------------------- */

@implementation GarnetDevice (GarnetM5Mtl4)

- (nullable id)newMTL4CommandQueue {
    return [self newMTL4CommandQueueWithDescriptor:nil error:nil];
}

- (nullable id)newMTL4CommandQueueWithDescriptor:(nullable id)descriptor
                                           error:(NSError * _Nullable * _Nullable)error {
    (void)descriptor;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    return [[GarnetNativeMTL4CommandQueue alloc] initWithCore:core device:self];
}

- (nullable id)newCommandAllocator {
    return [self newCommandAllocatorWithDescriptor:nil error:nil];
}

- (nullable id)newCommandAllocatorWithDescriptor:(nullable id)descriptor
                                           error:(NSError * _Nullable * _Nullable)error {
    (void)descriptor;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    return [[GarnetNativeMTL4CommandAllocator alloc] initWithCore:core
                                                           device:self
                                                    capacityBytes:kDefaultAllocatorBytes
                                                            error:error];
}

- (nullable id)newCommandBuffer {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) return nil;
    GarnetNativeCommandQueue *q =
        [[GarnetNativeCommandQueue alloc] initWithCore:core device:self maxCommandBufferCount:64];
    return [[GarnetNativeMTL4CommandBuffer alloc] initWithCore:core device:self backingQueue:q];
}

- (nullable id)newArgumentTableWithDescriptor:(id)descriptor
                                        error:(NSError * _Nullable * _Nullable)error {
    if (!descriptor) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"MTL4ArgumentTableDescriptor is nil");
        }
        return nil;
    }
    return [[GarnetNativeMTL4ArgumentTable alloc] initWithDevice:self];
}

- (nullable id)newCompilerWithDescriptor:(nullable id)descriptor
                                   error:(NSError * _Nullable * _Nullable)error {
    (void)descriptor;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    return [[GarnetNativeMTL4Compiler alloc] initWithCore:core device:self];
}

- (nullable id)newTensorWithDescriptor:(id)descriptor
                                 error:(NSError * _Nullable * _Nullable)error {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady || !descriptor) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid tensor descriptor");
        return nil;
    }
    id dimsObj = get_obj_prop(descriptor, "dimensions");
    const NSUInteger rank = get_uint_prop(dimsObj, "rank", 0);
    const NSInteger dt = get_int_prop(descriptor, "dataType", 0);
    const uint32_t bits = gm::native::mtl::mtl_tensor_data_type_bits(static_cast<int64_t>(dt));
    if (rank == 0 || bits == 0u) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"unsupported tensor shape/type");
        return nil;
    }
    uint64_t elems = 1ull;
    for (NSUInteger i = 0; i < rank; ++i) {
        const NSInteger e = get_extent_value(dimsObj, i);
        if (e <= 0) {
            if (error) *error = gm::native::mtl::make_native_objc_error(5, @"tensor extent must be > 0");
            return nil;
        }
        elems *= static_cast<uint64_t>(e);
    }
    const uint64_t bytes = (elems * bits + 7ull) / 8ull;
    GarnetNativeBuffer *buf = [self newBufferWithLength:static_cast<NSUInteger>(bytes)
                                                options:MTLResourceStorageModeShared];
    if (!buf) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"tensor backing alloc failed");
        return nil;
    }
    return [[GarnetNativeTensor alloc] initWithBuffer:buf offset:0 descriptor:descriptor error:error];
}

- (nullable id)newCounterHeapWithDescriptor:(id)descriptor
                                      error:(NSError * _Nullable * _Nullable)error {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    return [[GarnetNativeMTL4CounterHeap alloc] initWithCore:core
                                                      device:self
                                                  descriptor:descriptor
                                                       error:error];
}

- (nullable id)gmNewMtl4WmmaGemmPipelineWithDtypeTag:(uint8_t)dtypeTag
                                              transA:(BOOL)transA
                                              transB:(BOOL)transB
                                      aligned64x64x32:(BOOL)aligned
                                          tile128x128:(BOOL)tile128
                                           outputFp32:(BOOL)outputFp32
                                                error:(NSError * _Nullable * _Nullable)error {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    gm::native::NativeMlxWmmaCompileDesc desc{};
    desc.dtype_tag = dtypeTag;
    desc.trans_a = transA ? true : false;
    desc.trans_b = transB ? true : false;
    desc.aligned_64x64x32 = aligned ? true : false;
    desc.tile_128x128 = tile128 ? true : false;
    desc.output_fp32 = outputFp32 ? true : false;
    desc.name = "mtl4_matmul2d_wmma_gfx12";

    gm::native::NativeCompiledKernel kernel;
    std::string err;
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->compile_mlx_gemm_wmma_kernel(desc, kernel, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"MTL4 WMMA GEMM compile failed: %s", err.c_str()]);
            }
            return nil;
        }
    }
    return [[GarnetNativeMTL4ComputePipelineState alloc]
        initWithWmmaKernel:kernel
                    device:self
                     label:@"mtl4_matmul2d_wmma_gfx12"];
}

@end

@implementation GarnetNativeBuffer (GarnetM5Mtl4)

- (nullable id)newTensorWithDescriptor:(id)descriptor
                                offset:(NSUInteger)offset
                                 error:(NSError * _Nullable * _Nullable)error {
    return [[GarnetNativeTensor alloc] initWithBuffer:self
                                               offset:offset
                                           descriptor:descriptor
                                                error:error];
}

@end
