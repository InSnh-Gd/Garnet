/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_shell.mm - Pure-native Objective-C++ GarnetMetal.bundle shell.
 *
 * Wires the exported GarnetDevice ObjC principal class directly onto
 * src/garnet-metal/native/ and NativeMetal-AMD (AIR -> NIR -> ACO -> GFX12 UMQ).
 * Zero external Vulkan ICD, zero translation layer, zero runtime bytecode
 * converter, and zero fake-success stubs: unimplemented Metal selectors fail
 * closed with UNSUPPORTED telemetry.
 */
#import "gm_native_objc_shell.h"

#include "gm_native_compute_runner.h"
#include "gm_native_gfx_runner.h"
#include "gm_native_icb.h"
#include "gm_native_mem.h"
#include "gm_native_mesh_tess.h"
#include "gm_native_nir_bundle.h"
#include "gm_native_rt_bvh8.h"
#include "gm_native_rt_ift.h"
#include "gm_native_sparse_prt.h"
#include "gm_native_surface.h"
#include "gm_native_sync.h"
#include "gm_native_tile.h"

#include "gm_air_metadata.h"
#include "gm_air_to_nir.h"
#include "gm_bitcode_reader.h"
#include "gm_mesa_aco_bridge.h"
#include "gm_mesa_gfx_bridge.h"
#include "gm_mtlb_parser.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

static NSError *make_native_error(GMNativeMetalErrorCode code, NSString *detail) {
    return [NSError errorWithDomain:GM_NATIVE_METAL_ERROR_DOMAIN
                               code:code
                           userInfo:@{
                               NSLocalizedDescriptionKey : detail ?: @"native metal error",
                               @"GarnetNativeStatus" : (code == GMNativeMetalErrorUnsupported)
                                                           ? @"UNSUPPORTED"
                                                           : @"ERROR",
                           }];
}

static NSString *bar_class_name(gm::native::BarClass bc) {
    switch (bc) {
    case gm::native::BarClass::FullBar:
        return @"FullBar";
    case gm::native::BarClass::SmallBar:
        return @"SmallBar";
    default:
        return @"Unknown";
    }
}

static NSDictionary<NSString *, id> *build_subsystem_snapshot(
    const gm::native::NativeComputeRunner &runner,
    const gm::native::BarClassification &bar) {
    const gm::native::NativeGfxRunner gfx_probe;
    const gm::native::Gmnirb1Bundle bundle_probe;

    /* Real read-only capability facts pulled from each pure-native subsystem. */
    const uint32_t bgra8_col_fmt =
        gm_gfx12_spi_col_format_for(GM_COLOR_FMT_BGRA8_UNORM, false);
    const gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);
    const uint8_t probe_magic[4] = {0x42u, 0x43u, 0xC0u, 0xDEu};
    const uint8_t *unwrapped_ptr = nullptr;
    size_t unwrapped_size = 0;
    std::string unwrap_err;
    const bool bc_unwrap_ok =
        gm::air::unwrap_bitcode(probe_magic, sizeof(probe_magic), unwrapped_ptr, unwrapped_size, unwrap_err);
    const bool gmnirb_probe_zero_spv =
        !gm::native::gmnirb1_contains_spirv_magic(probe_magic, sizeof(probe_magic));

    return @{
        @"compute_runner" : @{
            @"initialized" : @(runner.is_initialized()),
            @"zero_page_va" : @(runner.zero_page_va()),
        },
        @"gfx_runner" : @{
            @"initialized" : @(gfx_probe.is_initialized()),
            @"spi_col_fmt_bgra8" : @(bgra8_col_fmt),
            @"hiz_wa_mode" : @(static_cast<uint32_t>(wa.hiz_wa)),
            @"has_vrs_export_bug" : @(wa.has_vrs_export_bug),
        },
        @"memory" : @{
            @"bar_class" : bar_class_name(bar.bar_class),
            @"vram_size_kb" : @(bar.vram_size_kb),
            @"vram_vis_size_kb" : @(bar.vram_vis_size_kb),
            @"visible_pct" : @(bar.visible_pct),
        },
        @"sync" : @{
            @"timeline_max_deps" : @(gm::native::kTimelineMaxDeps),
            @"shared_flag" : @(gm::native::kTimelineCreateSharedFlag),
        },
        @"surface" : @{
            @"addr3_sw_64kb_2d" : @(gm::native::kAddr3_64KB_2D),
        },
        @"nir_bundle" : @{
            @"format_version" : @(gm::native::kGmnirb1FormatVersion),
            @"header_bytes" : @(gm::native::kGmnirb1HeaderBytes),
            @"empty_entry_count" : @(bundle_probe.entries().size()),
            @"magic_probe_clean" : @(gmnirb_probe_zero_spv),
        },
        @"icb" : @{
            @"magic" : @(gm::native::kNativeIcbMagic),
            @"max_commands" : @(gm::native::kNativeIcbMaxCommands),
        },
        @"mesh_tess" : @{
            @"ngg_max_verts" : @(gm::native::kMeshGfx12NggMaxOutputVertices),
            @"ngg_max_prims" : @(gm::native::kMeshGfx12NggMaxOutputPrimitives),
            @"max_payload_bytes" : @(gm::native::kMeshMaxPayloadBytes),
        },
        @"tile" : @{
            @"max_lds_bytes" : @(gm::native::kTileMaxLdsBytes),
            @"max_color_attachments" : @(gm::native::kTileMaxColorAttachments),
        },
        @"sparse_prt" : @{
            @"page_size_64k" : @(gm::native::kSparsePageSize64KiB),
            @"max_mip_levels" : @(gm::native::kSparseMaxMipLevels),
        },
        @"rt_bvh8" : @{
            @"node_bytes" : @(gm::native::kNativeRtBvh8NodeBytes),
            @"header_bytes" : @(gm::native::kNativeRtBvh8HeaderBytes),
        },
        @"rt_ift" : @{
            @"table_entry_bytes" : @(gm::native::kNativeRtFnTableEntryBytes),
            @"inline_threshold" : @(gm::native::kNativeRtIftDefaultInlineThreshold),
        },
        @"compiler" : @{
            @"frontend" : @"NativeMetal-AMD (MTLB/Bitcode/AIR->NIR)",
            @"backend" : @"Mesa 27 NIR/ACO GFX12 (static, hidden)",
            @"bitcode_unwrap_probe" : @(bc_unwrap_ok),
        },
    };
}

} // namespace

@implementation GarnetDevice {
    std::unique_ptr<gm::native::NativeComputeRunner> _runner;
    std::mutex _runnerMutex;
    std::atomic<uint64_t> _unsupportedCalls;
    gm::native::BarClassification _barInfo;
    NSString *_deviceName;
    uint64_t _registryID;
    BOOL _ready;
}

- (nullable instancetype)initLiveWithError:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"failed to allocate GarnetDevice");
        }
        return nil;
    }

    _unsupportedCalls.store(0ull, std::memory_order_relaxed);
    _runner = std::make_unique<gm::native::NativeComputeRunner>();
    std::string err;
    if (!_runner->init(err)) {
        NSString *msg = [NSString stringWithFormat:@"NativeComputeRunner::init failed: %s",
                                                   err.c_str()];
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed, msg);
        }
        _runner.reset();
        return nil;
    }

    _barInfo = gm::native::classify_bar_from_radeon_info(_runner->radeon_info());
    const std::string &mkt = _runner->marketing_name();
    _deviceName = mkt.empty()
                      ? @"Garnet Native GFX12"
                      : [NSString stringWithUTF8String:mkt.c_str()];
    if (!_deviceName) {
        _deviceName = @"Garnet Native GFX12";
    }
    const gm_native_gpu_profile_t &prof = _runner->gpu_profile();
    _registryID = (static_cast<uint64_t>(prof.gc_version) << 16) |
                  (static_cast<uint64_t>(prof.num_se) << 8) |
                  static_cast<uint64_t>(prof.num_cu);
    _ready = YES;
    return self;
}

- (void)dealloc {
    std::lock_guard<std::mutex> lock(_runnerMutex);
    if (_runner) {
        _runner->shutdown();
        _runner.reset();
    }
}

+ (nullable GarnetDevice *)createDefaultDeviceWithError:(NSError * _Nullable * _Nullable)error {
    return [[GarnetDevice alloc] initLiveWithError:error];
}

+ (NSArray<GarnetDevice *> *)copyAllDevices {
    NSError *err = nil;
    GarnetDevice *dev = [GarnetDevice createDefaultDeviceWithError:&err];
    if (!dev) {
        return @[];
    }
    return @[ dev ];
}

+ (NSDictionary<NSString *, id> *)probeInfoWithError:(NSError * _Nullable * _Nullable)error {
    GarnetDevice *dev = [GarnetDevice createDefaultDeviceWithError:error];
    if (!dev) {
        return @{
            @"ok" : @NO,
            @"error" : (*error).localizedDescription ?: @"probe initialization failed",
        };
    }
    NSMutableDictionary<NSString *, id> *info = [[dev deviceInfoDictionary] mutableCopy];
    info[@"ok"] = @YES;
    return info;
}

- (BOOL)isReady {
    return _ready;
}

- (NSString *)name {
    return _deviceName;
}

- (uint64_t)registryID {
    return _registryID;
}

- (BOOL)isLowPower {
    return NO;
}

- (BOOL)isHeadless {
    return NO;
}

- (BOOL)isRemovable {
    return NO;
}

- (BOOL)hasUnifiedMemory {
    return NO;
}

- (uint64_t)recommendedMaxWorkingSetSize {
    if (_barInfo.vram_size_kb == 0) {
        return 0ull;
    }
    return _barInfo.vram_size_kb * 1024ull;
}

- (uint64_t)unsupportedSelectorCalls {
    return _unsupportedCalls.load(std::memory_order_relaxed);
}

- (NSDictionary<NSString *, id> *)deviceInfoDictionary {
    std::lock_guard<std::mutex> lock(_runnerMutex);
    if (!_runner || !_runner->is_initialized()) {
        return @{
            @"ready" : @NO,
            @"unsupported_selector_calls" : @(self.unsupportedSelectorCalls),
        };
    }
    const gm_native_gpu_profile_t &prof = _runner->gpu_profile();
    return @{
        @"ready" : @YES,
        @"name" : _deviceName,
        @"registry_id" : @(_registryID),
        @"is_gfx12" : @(prof.is_gfx12),
        @"gc_ver" : @(prof.gc_version),
        @"num_se" : @(prof.num_se),
        @"num_cu" : @(prof.num_cu),
        @"max_scratch_waves" : @(prof.max_scratch_waves),
        @"zero_page_va" : @(_runner->zero_page_va()),
        @"bar_class" : bar_class_name(_barInfo.bar_class),
        @"vram_size_kb" : @(_barInfo.vram_size_kb),
        @"vram_vis_size_kb" : @(_barInfo.vram_vis_size_kb),
        @"visible_pct" : @(_barInfo.visible_pct),
        @"unsupported_selector_calls" : @(self.unsupportedSelectorCalls),
        @"subsystems" : build_subsystem_snapshot(*_runner, _barInfo),
    };
}

- (BOOL)runAirVecAddSmokeWithBitcode:(NSData *)bitcode
                           entryName:(NSString *)entryName
                               error:(NSError * _Nullable * _Nullable)error {
    return [self runAirVecAddSmokeWithBitcode:bitcode
                                    entryName:entryName
                                   outDetails:nil
                                        error:error];
}

- (BOOL)runAirVecAddSmokeWithBitcode:(NSData *)bitcode
                           entryName:(NSString *)entryName
                          outDetails:(NSDictionary<NSString *, id> * _Nullable * _Nullable)outDetails
                               error:(NSError * _Nullable * _Nullable)error {
    if (!bitcode || bitcode.length == 0 || !entryName || entryName.length == 0) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInvalidArgument,
                                       @"bitcode and entryName must be non-empty");
        }
        return NO;
    }

    std::lock_guard<std::mutex> lock(_runnerMutex);
    if (!_runner || !_runner->is_initialized()) {
        if (error) {
            *error = make_native_error(GMNativeMetalErrorInitFailed,
                                       @"GarnetDevice compute runner is not initialized");
        }
        return NO;
    }

    constexpr uint32_t kCount = 64u;
    constexpr uint64_t kBytes = static_cast<uint64_t>(kCount) * sizeof(float);
    const uint32_t local_size[3] = {kCount, 1u, 1u};

    gm::native::NativeCompiledKernel kernel;
    std::string err;
    const bool compiled = _runner->compile_air_bitcode(
        static_cast<const uint8_t *>(bitcode.bytes),
        static_cast<size_t>(bitcode.length),
        std::string(entryName.UTF8String),
        local_size,
        kernel,
        err);
    if (!compiled) {
        if (error) {
            *error = make_native_error(
                GMNativeMetalErrorCompileFailed,
                [NSString stringWithFormat:@"AIR->NIR->ACO compile failed: %s", err.c_str()]);
        }
        return NO;
    }

    gm::native::NativeBuffer buf_a, buf_b, buf_dst;
    auto cleanup = [&]() {
        _runner->free_buffer(buf_dst);
        _runner->free_buffer(buf_b);
        _runner->free_buffer(buf_a);
    };

    if (!_runner->alloc_buffer(kBytes, false, buf_a, err) ||
        !_runner->alloc_buffer(kBytes, false, buf_b, err) ||
        !_runner->alloc_buffer(kBytes, false, buf_dst, err)) {
        cleanup();
        if (error) {
            *error = make_native_error(
                GMNativeMetalErrorDispatchFailed,
                [NSString stringWithFormat:@"buffer allocation failed: %s", err.c_str()]);
        }
        return NO;
    }

    auto *a = static_cast<float *>(buf_a.cpu);
    auto *b = static_cast<float *>(buf_b.cpu);
    auto *dst = static_cast<float *>(buf_dst.cpu);
    if (!a || !b || !dst) {
        cleanup();
        if (error) {
            *error = make_native_error(GMNativeMetalErrorDispatchFailed,
                                       @"allocated smoke buffers are not CPU-mapped");
        }
        return NO;
    }
    for (uint32_t i = 0; i < kCount; ++i) {
        a[i] = static_cast<float>(i) * 1.25f + 0.5f;
        b[i] = static_cast<float>(kCount - i) * 0.75f - 3.0f;
        dst[i] = -9999.0f;
    }

    gm::native::NativeDispatchSpec disp;
    disp.kernel = &kernel;
    disp.threads[0] = kCount;
    disp.threads[1] = 1u;
    disp.threads[2] = 1u;
    disp.groups[0] = 1u;
    disp.groups[1] = 1u;
    disp.groups[2] = 1u;
    disp.buffer_vas = {buf_a.gpu_va, buf_b.gpu_va, buf_dst.gpu_va};
    disp.buffer_access_flags = {
        GM_NATIVE_HAZARD_ACCESS_READ,
        GM_NATIVE_HAZARD_ACCESS_READ,
        GM_NATIVE_HAZARD_ACCESS_WRITE,
    };

    const gm::native::NativeSubmitResult res = _runner->run_dispatches({disp});
    if (!res.ok) {
        cleanup();
        if (error) {
            *error = make_native_error(
                GMNativeMetalErrorDispatchFailed,
                [NSString stringWithFormat:@"UMQ dispatch failed: %s", res.error.c_str()]);
        }
        return NO;
    }

    uint32_t mismatches = 0u;
    double max_err = 0.0;
    for (uint32_t i = 0; i < kCount; ++i) {
        const float expected = a[i] + b[i];
        const double diff = std::fabs(static_cast<double>(dst[i]) - static_cast<double>(expected));
        if (diff > max_err) {
            max_err = diff;
        }
        if (diff != 0.0) {
            ++mismatches;
        }
    }

    if (outDetails) {
        *outDetails = @{
            @"entry_name" : entryName,
            @"elements" : @(kCount),
            @"mismatches" : @(mismatches),
            @"max_err" : @(max_err),
            @"used_umq" : @(res.used_umq),
            @"seqno" : @(res.seqno),
            @"ib_dwords" : @(res.ib_dwords),
            @"code_size_bytes" : @(kernel.code_size),
            @"wave_size" : @(kernel.wave_size),
            @"num_vgprs" : @(kernel.num_vgprs),
            @"num_sgprs" : @(kernel.num_sgprs),
            @"lds_bytes" : @(kernel.lds_bytes),
        };
    }

    cleanup();

    if (mismatches != 0u || !res.used_umq) {
        if (error) {
            *error = make_native_error(
                GMNativeMetalErrorDispatchFailed,
                [NSString stringWithFormat:@"smoke verification failed: mismatches=%u max_err=%f used_umq=%d",
                                           mismatches, max_err, res.used_umq ? 1 : 0]);
        }
        return NO;
    }
    return YES;
}

/* -------------------------------------------------------------------------
 * Fail-closed unimplemented Metal selectors (never fake-success stubs).
 * ------------------------------------------------------------------------- */

- (nullable id)unsupportedSelector:(SEL)sel error:(NSError * _Nullable * _Nullable)error {
    _unsupportedCalls.fetch_add(1ull, std::memory_order_relaxed);
    if (error) {
        NSString *msg = [NSString stringWithFormat:
            @"UNSUPPORTED: selector -%@ is not implemented in the pure-native GarnetMetal prototype",
            NSStringFromSelector(sel)];
        *error = make_native_error(GMNativeMetalErrorUnsupported, msg);
    }
    return nil;
}

- (nullable id)newCommandQueue {
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount {
    (void)maxCommandBufferCount;
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options {
    (void)length;
    (void)options;
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newTextureWithDescriptor:(id)descriptor {
    (void)descriptor;
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newHeapWithDescriptor:(id)descriptor {
    (void)descriptor;
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newEvent {
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newSharedEvent {
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newIndirectCommandBufferWithDescriptor:(id)descriptor
                                      maxCommandCount:(NSUInteger)maxCount
                                              options:(NSUInteger)options {
    (void)descriptor;
    (void)maxCount;
    (void)options;
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newAccelerationStructureWithDescriptor:(id)descriptor {
    (void)descriptor;
    return [self unsupportedSelector:_cmd error:nil];
}

- (nullable id)newLibraryWithSource:(NSString *)source
                            options:(nullable id)options
                              error:(NSError * _Nullable * _Nullable)error {
    (void)source;
    (void)options;
    return [self unsupportedSelector:_cmd error:error];
}

- (nullable id)newLibraryWithData:(dispatch_data_t)data
                            error:(NSError * _Nullable * _Nullable)error {
    (void)data;
    return [self unsupportedSelector:_cmd error:error];
}

- (nullable id)newComputePipelineStateWithFunction:(id)computeFunction
                                             error:(NSError * _Nullable * _Nullable)error {
    (void)computeFunction;
    return [self unsupportedSelector:_cmd error:error];
}

- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                                              error:(NSError * _Nullable * _Nullable)error {
    (void)descriptor;
    return [self unsupportedSelector:_cmd error:error];
}

@end
