/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet-native-m1-bench.mm - Standalone macOS GFX12 pure-native compute and
 * blit benchmark and conformance harness.
 *
 * Benchmarks (interleaved A/B against live system Metal):
 *  1. 100-dispatch 4 MiB compute bandwidth loop (matching garnet_perf_bench)
 *  2. 50-copy 4 MiB and 16 MiB blit bandwidth loops
 *
 * Conformance & triage checks (byte-exact vs live system Metal, 0 IRQ faults):
 *  - Per-CB hazard elision vs GARNET_HAZARD_TRACK=0 conservative barriers
 *  - Ragged dispatchThreads: under GARNET_PARTIAL_TG=1 and GARNET_PARTIAL_TG=0
 *  - Aligned 16B and unaligned head/tail buffer copy + buffer fill
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <mach/mach_time.h>
#import <objc/message.h>

#include "native/gm_native_blit_pure.h"
#include "native/gm_native_compute_runner.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

static uint64_t now_ns() {
    static mach_timebase_info_data_t tb = {};
    if (tb.denom == 0)
        mach_timebase_info(&tb);
    return (mach_absolute_time() * tb.numer) / tb.denom;
}

static double median_of(std::vector<double> vals) {
    if (vals.empty())
        return 0.0;
    std::sort(vals.begin(), vals.end());
    const size_t mid = vals.size() / 2;
    if ((vals.size() & 1u) == 1u)
        return vals[mid];
    return 0.5 * (vals[mid - 1] + vals[mid]);
}

static const char *kBenchShadersMSL = R"MSL(
#include <metal_stdlib>
using namespace metal;

kernel void k_fill(device uint *out [[buffer(0)]],
                   uint gid [[thread_position_in_grid]]) {
    out[gid] = gid ^ 0x5A5A5A5Au;
}

kernel void blit_copy_vec16_fast(device const uint4 *src [[buffer(0)]],
                                 device uint4 *dst [[buffer(1)]],
                                 uint tgid [[threadgroup_position_in_grid]],
                                 uint lid [[thread_position_in_threadgroup]]) {
    uint base = tgid * 256u + lid;
    uint4 v0 = src[base + 0u];
    uint4 v1 = src[base + 64u];
    uint4 v2 = src[base + 128u];
    uint4 v3 = src[base + 192u];
    dst[base + 0u] = v0;
    dst[base + 64u] = v1;
    dst[base + 128u] = v2;
    dst[base + 192u] = v3;
}

struct BlitParams {
    uint src_elem_offset;
    uint dst_elem_offset;
    uint count;
    uint fill_word;
};

kernel void blit_copy_vec16(device const uint4 *src [[buffer(0)]],
                            device uint4 *dst [[buffer(1)]],
                            constant BlitParams &p [[buffer(2)]],
                            uint gid [[thread_position_in_grid]]) {
    if (gid < p.count) {
        dst[p.dst_elem_offset + gid] = src[p.src_elem_offset + gid];
    }
}

kernel void blit_copy_byte(device const uchar *src [[buffer(0)]],
                           device uchar *dst [[buffer(1)]],
                           constant BlitParams &p [[buffer(2)]],
                           uint gid [[thread_position_in_grid]]) {
    if (gid < p.count) {
        dst[p.dst_elem_offset + gid] = src[p.src_elem_offset + gid];
    }
}

kernel void blit_fill_u32(device uint *dst [[buffer(0)]],
                          constant BlitParams &p [[buffer(1)]],
                          uint gid [[thread_position_in_grid]]) {
    if (gid < p.count) {
        dst[p.dst_elem_offset + gid] = p.fill_word;
    }
}

kernel void blit_fill_byte(device uchar *dst [[buffer(0)]],
                           constant BlitParams &p [[buffer(1)]],
                           uint gid [[thread_position_in_grid]]) {
    if (gid < p.count) {
        dst[p.dst_elem_offset + gid] = uchar(p.fill_word & 0xFFu);
    }
}

struct RaggedParams {
    uint origin_x;
    uint origin_y;
    uint origin_z;
    uint grid_x;
    uint grid_y;
    uint grid_z;
};

kernel void ragged_fill_3d(device uint *dst [[buffer(0)]],
                           constant RaggedParams &p [[buffer(1)]],
                           uint3 tid [[thread_position_in_grid]]) {
    uint x = p.origin_x + tid.x;
    uint y = p.origin_y + tid.y;
    uint z = p.origin_z + tid.z;
    if (x < p.grid_x && y < p.grid_y && z < p.grid_z) {
        uint idx = (z * p.grid_y + y) * p.grid_x + x;
        dst[idx] = (z << 20u) ^ (y << 10u) ^ x ^ 0xA5A50001u;
    }
}
)MSL";

struct BlitParamsHost {
    uint32_t src_elem_offset;
    uint32_t dst_elem_offset;
    uint32_t count;
    uint32_t fill_word;
};

struct RaggedParamsHost {
    uint32_t origin_x;
    uint32_t origin_y;
    uint32_t origin_z;
    uint32_t grid_x;
    uint32_t grid_y;
    uint32_t grid_z;
};

static uint64_t query_garnet_irq_faults(bool &out_found) {
    out_found = false;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("GarnetDriver"));
    if (!svc)
        return 0;
    uint64_t total_faults = 0;
    const char *keys[2] = {"Garnet,IRQFaults", "Garnet,IRQCPErrors"};
    for (int i = 0; i < 2; ++i) {
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, keys[i], kCFStringEncodingUTF8);
        CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, k, kCFAllocatorDefault, 0);
        CFRelease(k);
        if (prop) {
            if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
                int64_t val = 0;
                if (CFNumberGetValue(static_cast<CFNumberRef>(prop), kCFNumberSInt64Type, &val)) {
                    out_found = true;
                    if (val > 0)
                        total_faults += static_cast<uint64_t>(val);
                }
            }
            CFRelease(prop);
        }
    }
    IOObjectRelease(svc);
    return total_faults;
}

static NSData *extract_function_air_bitcode(id<MTLFunction> fn) {
    if (!fn)
        return nil;
    SEL sel = sel_registerName("bitcodeData");
    if (![fn respondsToSelector:sel])
        return nil;
    id obj = ((id (*)(id, SEL))objc_msgSend)(fn, sel);
    return [obj isKindOfClass:NSData.class] ? static_cast<NSData *>(obj) : nil;
}

static id<MTLDevice> pick_garnet_device() {
    NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
    for (id<MTLDevice> d in devs) {
        NSString *name = d.name ?: @"";
        if ([name rangeOfString:@"Garnet" options:NSCaseInsensitiveSearch].location != NSNotFound ||
            [name rangeOfString:@"Radeon" options:NSCaseInsensitiveSearch].location != NSNotFound ||
            [name rangeOfString:@"AMD" options:NSCaseInsensitiveSearch].location != NSNotFound) {
            return d;
        }
    }
    return MTLCreateSystemDefaultDevice();
}

static bool compare_bytes(const char *label, const void *actual, const void *expected, size_t n) {
    const auto *a = static_cast<const uint8_t *>(actual);
    const auto *e = static_cast<const uint8_t *>(expected);
    size_t bad = 0;
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != e[i]) {
            if (bad < 4) {
                std::fprintf(stderr, "  [%s] byte mismatch at %zu: actual=0x%02x expected=0x%02x\n",
                             label, i, a[i], e[i]);
            }
            ++bad;
        }
    }
    return bad == 0;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        int warmup_rounds = 3;
        int bench_rounds = 5;
        for (int i = 1; i + 1 < argc; ++i) {
            if (std::strcmp(argv[i], "--warmup") == 0) {
                warmup_rounds = std::max(3, std::atoi(argv[i + 1]));
            } else if (std::strcmp(argv[i], "--rounds") == 0) {
                bench_rounds = std::max(5, std::atoi(argv[i + 1]));
            }
        }

        bool faults_found = false;
        const uint64_t faults_before = query_garnet_irq_faults(faults_found);

        id<MTLDevice> mtl_dev = pick_garnet_device();
        if (!mtl_dev) {
            std::fprintf(stderr, "FAIL: no Metal device available\n");
            return 1;
        }
        id<MTLCommandQueue> mtl_q = [mtl_dev newCommandQueue];
        if (!mtl_q) {
            std::fprintf(stderr, "FAIL: newCommandQueue failed\n");
            return 1;
        }

        NSError *mtl_err = nil;
        id<MTLLibrary> mtl_lib =
            [mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:kBenchShadersMSL]
                                  options:nil
                                    error:&mtl_err];
        if (!mtl_lib) {
            std::fprintf(stderr, "FAIL: Metal library compile failed: %s\n",
                         mtl_err ? mtl_err.localizedDescription.UTF8String : "unknown");
            return 1;
        }

        gm::native::NativeComputeRunner runner;
        std::string err;
        if (!runner.init(err)) {
            std::fprintf(stderr, "FAIL: NativeComputeRunner::init: %s\n", err.c_str());
            return 1;
        }

        std::printf("System Metal device: %s\n", mtl_dev.name.UTF8String);
        std::printf("Native GFX12 device: %s (GC=0x%06x, SE=%u, CU=%u)\n",
                    runner.marketing_name().c_str(),
                    runner.gpu_profile().gc_version,
                    runner.gpu_profile().num_se,
                    runner.gpu_profile().num_cu);
        std::printf("Benchmark schedule: warmup=%d rounds=%d (interleaved A/B)\n\n",
                    warmup_rounds, bench_rounds);

        auto compile_native = [&](const char *name,
                                  uint32_t lx, uint32_t ly, uint32_t lz,
                                  gm::native::NativeCompiledKernel &out_k) -> bool {
            id<MTLFunction> fn = [mtl_lib newFunctionWithName:[NSString stringWithUTF8String:name]];
            NSData *bc = extract_function_air_bitcode(fn);
            if (!bc || bc.length == 0) {
                err = std::string("missing AIR bitcode for ") + name;
                return false;
            }
            const uint32_t local_sz[3] = {lx, ly, lz};
            return runner.compile_air_bitcode(static_cast<const uint8_t *>(bc.bytes),
                                              bc.length, name, local_sz, out_k, err);
        };

        gm::native::NativeCompiledKernel k_fill, k_copy16_fast, k_copy16, k_copy1, k_fill32, k_fill1, k_meta_copy;
        if (!compile_native("k_fill", 64u, 1u, 1u, k_fill) ||
            !compile_native("blit_copy_vec16_fast", 64u, 1u, 1u, k_copy16_fast) ||
            !compile_native("blit_copy_vec16", 64u, 1u, 1u, k_copy16) ||
            !compile_native("blit_copy_byte", 64u, 1u, 1u, k_copy1) ||
            !compile_native("blit_fill_u32", 64u, 1u, 1u, k_fill32) ||
            !compile_native("blit_fill_byte", 64u, 1u, 1u, k_fill1) ||
            !runner.compile_meta_buffer_copy(k_meta_copy, err)) {
            std::fprintf(stderr, "FAIL: kernel compile error: %s\n", err.c_str());
            return 1;
        }

        id<MTLFunction> fn_fill = [mtl_lib newFunctionWithName:@"k_fill"];
        id<MTLComputePipelineState> pso_fill =
            [mtl_dev newComputePipelineStateWithFunction:fn_fill error:&mtl_err];
        if (!pso_fill) {
            std::fprintf(stderr, "FAIL: Metal PSO k_fill failed\n");
            return 1;
        }

        int failures = 0;

        /* ================================================================
         * BENCHMARK 1: 100-dispatch 4 MiB Compute Bandwidth (Interleaved A/B)
         * Matches garnet_perf_bench.m exactly (4 MiB private buffer, 100 dispatches).
         * ================================================================ */
        {
            constexpr uint64_t kCompBytes = 4ull * 1024ull * 1024ull;
            constexpr uint32_t kCompElems = static_cast<uint32_t>(kCompBytes / sizeof(uint32_t));
            constexpr uint32_t kCompIters = 100u;

            id<MTLBuffer> mtl_buf =
                [mtl_dev newBufferWithLength:kCompBytes options:MTLResourceStorageModePrivate];
            gm::native::NativeBuffer nat_buf;
            if (!mtl_buf || !runner.alloc_private_buffer(kCompBytes, nat_buf, err)) {
                std::fprintf(stderr, "FAIL [bench-compute] buffer alloc: %s\n", err.c_str());
                return 1;
            }

            std::vector<gm::native::NativeDispatchSpec> specs(kCompIters);
            for (uint32_t i = 0; i < kCompIters; ++i) {
                specs[i].kernel = &k_fill;
                specs[i].threads[0] = 64u;
                specs[i].groups[0] = kCompElems / 64u;
                specs[i].buffer_vas = {nat_buf.gpu_va};
                specs[i].buffer_access_flags = {GM_NATIVE_HAZARD_ACCESS_WRITE};
            }
            gm::native::NativeSubmitOptions sub_opts;
            sub_opts.skip_start_barrier = true;
            sub_opts.skip_end_host_barrier = true;

            auto run_metal_compute = [&]() -> double {
                const uint64_t t0 = now_ns();
                id<MTLCommandBuffer> cb = [mtl_q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso_fill];
                [enc setBuffer:mtl_buf offset:0 atIndex:0];
                const MTLSize tg = MTLSizeMake(64, 1, 1);
                const MTLSize grid = MTLSizeMake(kCompElems, 1, 1);
                for (uint32_t i = 0; i < kCompIters; ++i) {
                    [enc dispatchThreads:grid threadsPerThreadgroup:tg];
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double ms = static_cast<double>(now_ns() - t0) / 1e6;
                return (cb.status == MTLCommandBufferStatusCompleted) ? ms : -1.0;
            };

            gm::native::NativeSubmitResult last_sub;
            auto run_native_compute = [&]() -> double {
                const uint64_t t0 = now_ns();
                last_sub = runner.run_dispatches_ex(specs, sub_opts);
                const double ms = static_cast<double>(now_ns() - t0) / 1e6;
                return last_sub.ok ? ms : -1.0;
            };

            for (int w = 0; w < warmup_rounds; ++w) {
                (void)run_metal_compute();
                (void)run_native_compute();
            }

            std::vector<double> mtl_gbs, nat_gbs;
            const double total_gb = (static_cast<double>(kCompBytes) * kCompIters) / 1e9;
            for (int r = 0; r < bench_rounds; ++r) {
                double m_ms = 0.0, n_ms = 0.0;
                if ((r & 1) == 0) {
                    m_ms = run_metal_compute();
                    n_ms = run_native_compute();
                } else {
                    n_ms = run_native_compute();
                    m_ms = run_metal_compute();
                }
                if (m_ms <= 0.0 || n_ms <= 0.0) {
                    std::fprintf(stderr, "FAIL [bench-compute] round %d failed (m=%.2f n=%.2f: %s)\n",
                                 r, m_ms, n_ms, last_sub.error.c_str());
                    ++failures;
                    break;
                }
                mtl_gbs.push_back(total_gb / (m_ms / 1e3));
                nat_gbs.push_back(total_gb / (n_ms / 1e3));
                std::printf("  [compute 100x4MiB r%d] metal=%6.2f GB/s (%.3f ms) | native=%6.2f GB/s (%.3f ms)\n",
                            r, mtl_gbs.back(), m_ms, nat_gbs.back(), n_ms);
            }

            const double med_m = median_of(mtl_gbs);
            const double med_n = median_of(nat_gbs);
            std::printf("SUMMARY compute_100x4MiB: metal_med=%.2f GB/s native_med=%.2f GB/s ratio=%.4fx "
                        "(ib_dw=%u, l0_barriers=%u, set_sh_elisions=%u, slot_reuses=%u, umq=%d)\n\n",
                        med_m, med_n, med_m > 0.0 ? (med_n / med_m) : 0.0,
                        last_sub.ib_dwords, last_sub.l0_barriers,
                        last_sub.set_sh_elisions, last_sub.stage_table_reuses,
                        last_sub.used_umq ? 1 : 0);

            runner.free_buffer(nat_buf);
        }

        /* ================================================================
         * BENCHMARK 2: 4 MiB and 16 MiB Blit Bandwidth (50 copies, Interleaved A/B)
         * ================================================================ */
        const uint64_t blit_sizes[2] = {4ull * 1024ull * 1024ull, 16ull * 1024ull * 1024ull};
        for (int s_idx = 0; s_idx < 2; ++s_idx) {
            const uint64_t copy_bytes = blit_sizes[s_idx];
            constexpr uint32_t kBlitIters = 50u;
            const uint32_t vec16_elems = static_cast<uint32_t>(copy_bytes / 16ull);

            id<MTLBuffer> mtl_src =
                [mtl_dev newBufferWithLength:copy_bytes options:MTLResourceStorageModePrivate];
            id<MTLBuffer> mtl_dst =
                [mtl_dev newBufferWithLength:copy_bytes options:MTLResourceStorageModePrivate];
            gm::native::NativeBuffer nat_src, nat_dst;
            if (!mtl_src || !mtl_dst ||
                !runner.alloc_private_buffer(copy_bytes, nat_src, err) ||
                !runner.alloc_private_buffer(copy_bytes, nat_dst, err)) {
                std::fprintf(stderr, "FAIL [bench-blit %llu MiB] alloc: %s\n",
                             (unsigned long long)(copy_bytes >> 20), err.c_str());
                return 1;
            }

            std::vector<gm::native::NativeDispatchSpec> specs(kBlitIters);
            std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> sdma_specs(kBlitIters);
            for (uint32_t i = 0; i < kBlitIters; ++i) {
                specs[i].kernel = &k_copy16_fast;
                specs[i].threads[0] = 64u;
                specs[i].groups[0] = (vec16_elems / 4u) / 64u;
                specs[i].buffer_vas = {nat_src.gpu_va, nat_dst.gpu_va};
                specs[i].buffer_access_flags = {
                    GM_NATIVE_HAZARD_ACCESS_READ,
                    GM_NATIVE_HAZARD_ACCESS_WRITE,
                };
                sdma_specs[i].src_va = nat_src.gpu_va;
                sdma_specs[i].dst_va = nat_dst.gpu_va;
                sdma_specs[i].byte_count = copy_bytes;
            }
            gm::native::NativeSubmitOptions sub_opts;
            sub_opts.skip_start_barrier = true;
            sub_opts.skip_end_host_barrier = true;

            auto run_metal_blit = [&]() -> double {
                const uint64_t t0 = now_ns();
                id<MTLCommandBuffer> cb = [mtl_q commandBuffer];
                id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
                for (uint32_t i = 0; i < kBlitIters; ++i) {
                    [enc copyFromBuffer:mtl_src sourceOffset:0
                               toBuffer:mtl_dst destinationOffset:0
                                   size:copy_bytes];
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const double ms = static_cast<double>(now_ns() - t0) / 1e6;
                return (cb.status == MTLCommandBufferStatusCompleted) ? ms : -1.0;
            };

            gm::native::NativeSubmitResult last_sub, last_sdma;
            auto run_native_blit = [&]() -> double {
                const uint64_t t0 = now_ns();
                last_sub = runner.run_dispatches_ex(specs, sub_opts);
                const double ms = static_cast<double>(now_ns() - t0) / 1e6;
                return last_sub.ok ? ms : -1.0;
            };
            auto run_native_sdma = [&]() -> double {
                const uint64_t t0 = now_ns();
                last_sdma = runner.run_sdma_copies(sdma_specs);
                const double ms = static_cast<double>(now_ns() - t0) / 1e6;
                return last_sdma.ok ? ms : -1.0;
            };

            for (int w = 0; w < warmup_rounds; ++w) {
                (void)run_metal_blit();
                (void)run_native_blit();
            }

            std::vector<double> mtl_gbs, nat_gbs, sdma_gbs;
            const double total_gb = (static_cast<double>(copy_bytes) * kBlitIters) / 1e9;
            for (int r = 0; r < bench_rounds; ++r) {
                double m_ms = 0.0, n_ms = 0.0;
                if ((r & 1) == 0) {
                    m_ms = run_metal_blit();
                    n_ms = run_native_blit();
                } else {
                    n_ms = run_native_blit();
                    m_ms = run_metal_blit();
                }
                if (m_ms <= 0.0 || n_ms <= 0.0) {
                    std::fprintf(stderr, "FAIL [bench-blit %lluMiB] round %d failed (m=%.2f n=%.2f: %s)\n",
                                 (unsigned long long)(copy_bytes >> 20), r, m_ms, n_ms, last_sub.error.c_str());
                    ++failures;
                    break;
                }
                mtl_gbs.push_back(total_gb / (m_ms / 1e3));
                nat_gbs.push_back(total_gb / (n_ms / 1e3));
            }
            /* Run SDMA v7.0 COPY_LINEAR separately so its GCR_REQ GL2 invalidate does not perturb compute A/B. */
            (void)run_native_sdma();
            for (int r = 0; r < 3; ++r) {
                const double s_ms = run_native_sdma();
                if (s_ms <= 0.0) {
                    std::fprintf(stderr, "FAIL [bench-blit-sdma %lluMiB] failed: %s\n",
                                 (unsigned long long)(copy_bytes >> 20), last_sdma.error.c_str());
                    ++failures;
                    break;
                }
                sdma_gbs.push_back(total_gb / (s_ms / 1e3));
            }
            const double med_m = median_of(mtl_gbs);
            const double med_n = median_of(nat_gbs);
            const double med_s = median_of(sdma_gbs);
            std::printf("SUMMARY blit_50x%lluMiB: metal_med=%.2f GB/s compute64_med=%.2f GB/s (%.4fx) "
                        "sdma7_med=%.2f GB/s (%.4fx) (ib_dw=%u, l0_barriers=%u, sdma_dw=%u, sdma_umq=%d)\n",
                        (unsigned long long)(copy_bytes >> 20),
                        med_m, med_n, med_m > 0.0 ? (med_n / med_m) : 0.0,
                        med_s, med_m > 0.0 ? (med_s / med_m) : 0.0,
                        last_sub.ib_dwords, last_sub.l0_barriers, last_sdma.ib_dwords,
                        last_sdma.used_umq ? 1 : 0);

            runner.free_buffer(nat_src);
            runner.free_buffer(nat_dst);
        }
        std::printf("\n");

        /* ================================================================
         * CONFORMANCE 1: Hazard Elision vs GARNET_HAZARD_TRACK=0
         * ================================================================ */
        {
            constexpr uint32_t kElems = 1024u;
            gm::native::NativeBuffer bufs[4];
            for (int i = 0; i < 4; ++i) {
                if (!runner.alloc_buffer(kElems * 4u, true, bufs[i], err)) {
                    std::fprintf(stderr, "FAIL [conformance-hazard] alloc: %s\n", err.c_str());
                    return 1;
                }
                std::memset(bufs[i].cpu, 0, kElems * 4u);
            }

            std::vector<gm::native::NativeDispatchSpec> indep(4);
            for (int i = 0; i < 4; ++i) {
                indep[i].kernel = &k_fill;
                indep[i].threads[0] = 64u;
                indep[i].groups[0] = kElems / 64u;
                indep[i].buffer_vas = {bufs[i].gpu_va};
                indep[i].buffer_access_flags = {GM_NATIVE_HAZARD_ACCESS_WRITE};
            }

            gm::native::NativeSubmitOptions opts_on;
            opts_on.hazard_track_override = 1;
            auto sub_on = runner.run_dispatches_ex(indep, opts_on);

            std::vector<uint32_t> expected(kElems);
            for (uint32_t i = 0; i < kElems; ++i)
                expected[i] = i ^ 0x5A5A5A5Au;

            bool data_ok = true;
            for (int i = 0; i < 4; ++i) {
                data_ok = data_ok && compare_bytes("hazard_on", bufs[i].cpu, expected.data(), kElems * 4u);
                std::memset(bufs[i].cpu, 0, kElems * 4u);
            }

            gm::native::NativeSubmitOptions opts_off;
            opts_off.hazard_track_override = 0;
            auto sub_off = runner.run_dispatches_ex(indep, opts_off);
            for (int i = 0; i < 4; ++i) {
                data_ok = data_ok && compare_bytes("hazard_off", bufs[i].cpu, expected.data(), kElems * 4u);
                runner.free_buffer(bufs[i]);
            }

            const bool ok = sub_on.ok && sub_off.ok && data_ok &&
                            sub_on.l0_barriers == 0u && sub_on.barriers_elided == 3u &&
                            sub_off.l0_barriers == 3u && sub_off.barriers_elided == 0u;
            std::printf("[CONFORMANCE 1/3] hazard_tracking (on: l0=%u elided=%u | off: l0=%u elided=%u): %s\n",
                        sub_on.l0_barriers, sub_on.barriers_elided,
                        sub_off.l0_barriers, sub_off.barriers_elided,
                        ok ? "PASS" : "FAIL");
            if (!ok)
                ++failures;
        }

        /* ================================================================
         * CONFORMANCE 2: Ragged dispatchThreads (GARNET_PARTIAL_TG=1 vs =0)
         * ================================================================ */
        {
            const uint32_t grid[3] = {37u, 13u, 5u};
            const uint32_t nom[3] = {8u, 4u, 4u};
            const uint32_t total = grid[0] * grid[1] * grid[2];
            const uint32_t guard_elems = 64u;
            const uint32_t alloc_bytes = (total + guard_elems) * sizeof(uint32_t);
            constexpr uint32_t kCanary = 0xCAFEBABEu;

            id<MTLFunction> fn_rag = [mtl_lib newFunctionWithName:@"ragged_fill_3d"];
            id<MTLComputePipelineState> pso_rag =
                [mtl_dev newComputePipelineStateWithFunction:fn_rag error:&mtl_err];
            id<MTLBuffer> mtl_out =
                [mtl_dev newBufferWithLength:alloc_bytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> mtl_p =
                [mtl_dev newBufferWithLength:sizeof(RaggedParamsHost) options:MTLResourceStorageModeShared];
            if (!pso_rag || !mtl_out || !mtl_p) {
                std::fprintf(stderr, "FAIL [conformance-ragged] Metal setup failed\n");
                return 1;
            }
            auto *mo = static_cast<uint32_t *>(mtl_out.contents);
            for (uint32_t i = 0; i < total + guard_elems; ++i)
                mo[i] = kCanary;
            RaggedParamsHost rp_mtl = {0u, 0u, 0u, grid[0], grid[1], grid[2]};
            std::memcpy(mtl_p.contents, &rp_mtl, sizeof(rp_mtl));
            {
                id<MTLCommandBuffer> cb = [mtl_q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso_rag];
                [enc setBuffer:mtl_out offset:0 atIndex:0];
                [enc setBuffer:mtl_p offset:0 atIndex:1];
                [enc dispatchThreads:MTLSizeMake(grid[0], grid[1], grid[2])
                    threadsPerThreadgroup:MTLSizeMake(nom[0], nom[1], nom[2])];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }

            gm::native::NativeBuffer nat_out, nat_params[GM_NATIVE_MAX_DECOMPOSED_REGIONS];
            if (!runner.alloc_buffer(alloc_bytes, true, nat_out, err)) {
                std::fprintf(stderr, "FAIL [conformance-ragged] alloc: %s\n", err.c_str());
                return 1;
            }
            for (uint32_t i = 0; i < GM_NATIVE_MAX_DECOMPOSED_REGIONS; ++i) {
                if (!runner.alloc_buffer(256u, true, nat_params[i], err)) {
                    std::fprintf(stderr, "FAIL [conformance-ragged] param alloc: %s\n", err.c_str());
                    return 1;
                }
            }

            bool ragged_ok = true;
            for (int mode = 0; mode < 2; ++mode) {
                const bool partial_enabled = (mode == 0);
                gm_native_dispatch_threads_plan_t plan = {};
                if (!gm_native_plan_dispatch_threads(grid, nom, false, partial_enabled, &plan) ||
                    plan.partial_tg_en) {
                    ragged_ok = false;
                    break;
                }
                auto *no = static_cast<uint32_t *>(nat_out.cpu);
                for (uint32_t i = 0; i < total + guard_elems; ++i)
                    no[i] = kCanary;

                std::vector<gm::native::NativeCompiledKernel> region_kernels(plan.decomp.count);
                std::vector<gm::native::NativeDispatchSpec> dispatches(plan.decomp.count);
                for (uint32_t r = 0; r < plan.decomp.count; ++r) {
                    const gm_native_grid_region_t &reg = plan.decomp.regions[r];
                    if (!compile_native("ragged_fill_3d", reg.local[0], reg.local[1], reg.local[2],
                                        region_kernels[r])) {
                        std::fprintf(stderr, "FAIL [conformance-ragged] compile region %u: %s\n",
                                     r, err.c_str());
                        ragged_ok = false;
                        break;
                    }
                    RaggedParamsHost rp = {
                        reg.origin[0], reg.origin[1], reg.origin[2],
                        grid[0], grid[1], grid[2],
                    };
                    std::memcpy(nat_params[r].cpu, &rp, sizeof(rp));
                    dispatches[r].kernel = &region_kernels[r];
                    dispatches[r].threads[0] = reg.local[0];
                    dispatches[r].threads[1] = reg.local[1];
                    dispatches[r].threads[2] = reg.local[2];
                    dispatches[r].groups[0] = reg.groups[0];
                    dispatches[r].groups[1] = reg.groups[1];
                    dispatches[r].groups[2] = reg.groups[2];
                    dispatches[r].buffer_vas = {nat_out.gpu_va, nat_params[r].gpu_va};
                    dispatches[r].buffer_access_flags = {
                        GM_NATIVE_HAZARD_ACCESS_WRITE,
                        GM_NATIVE_HAZARD_ACCESS_READ,
                    };
                }
                if (ragged_ok) {
                    auto sub = runner.run_dispatches(dispatches);
                    const char *tag = partial_enabled ? "ragged_ptg1" : "ragged_ptg0_decomp";
                    ragged_ok = sub.ok && compare_bytes(tag, nat_out.cpu, mtl_out.contents, alloc_bytes);
                }
            }

            std::printf("[CONFORMANCE 2/3] ragged_dispatchThreads (37x13x5, PTG=1 & PTG=0 decomp): %s\n",
                        ragged_ok ? "PASS" : "FAIL");
            if (!ragged_ok)
                ++failures;

            for (uint32_t i = 0; i < GM_NATIVE_MAX_DECOMPOSED_REGIONS; ++i)
                runner.free_buffer(nat_params[i]);
            runner.free_buffer(nat_out);
        }

        /* ================================================================
         * CONFORMANCE 3: Buffer Copy (Unaligned Head+Vec16+Tail) & Fill
         * ================================================================ */
        {
            constexpr uint64_t kBufBytes = 8192ull;
            constexpr uint64_t kSrcOff = 3ull;
            constexpr uint64_t kDstOff = 3ull;
            constexpr uint64_t kCopyLen = 4099ull; /* 13B head + 4080B vec16 + 6B tail */
            constexpr uint64_t kFillOff = 5ull;
            constexpr uint64_t kFillLen = 1027ull; /* 3B head + 1024B u32 + 0B tail */
            constexpr uint8_t kFillByte = 0x5Cu;

            id<MTLBuffer> m_src = [mtl_dev newBufferWithLength:kBufBytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> m_dst = [mtl_dev newBufferWithLength:kBufBytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> m_fill = [mtl_dev newBufferWithLength:kBufBytes options:MTLResourceStorageModeShared];
            gm::native::NativeBuffer n_src, n_dst, n_fill, n_p[6];
            if (!m_src || !m_dst || !m_fill ||
                !runner.alloc_buffer(kBufBytes, true, n_src, err) ||
                !runner.alloc_buffer(kBufBytes, true, n_dst, err) ||
                !runner.alloc_buffer(kBufBytes, true, n_fill, err)) {
                std::fprintf(stderr, "FAIL [conformance-blit] alloc: %s\n", err.c_str());
                return 1;
            }
            for (int i = 0; i < 6; ++i) {
                if (!runner.alloc_buffer(256u, true, n_p[i], err)) {
                    std::fprintf(stderr, "FAIL [conformance-blit] param alloc: %s\n", err.c_str());
                    return 1;
                }
            }

            auto *ms = static_cast<uint8_t *>(m_src.contents);
            auto *ns = static_cast<uint8_t *>(n_src.cpu);
            for (size_t i = 0; i < kBufBytes; ++i)
                ms[i] = ns[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
            std::memset(m_dst.contents, 0xEE, kBufBytes);
            std::memset(n_dst.cpu, 0xEE, kBufBytes);
            std::memset(m_fill.contents, 0xCC, kBufBytes);
            std::memset(n_fill.cpu, 0xCC, kBufBytes);

            {
                id<MTLCommandBuffer> cb = [mtl_q commandBuffer];
                id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
                [enc copyFromBuffer:m_src sourceOffset:kSrcOff
                           toBuffer:m_dst destinationOffset:kDstOff
                               size:kCopyLen];
                [enc fillBuffer:m_fill range:NSMakeRange(kFillOff, kFillLen) value:kFillByte];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }

            gm_native_blit_buf_copy_req_t c_req = {};
            c_req.src_bo_id = n_src.gpu_va;
            c_req.src_gpu_va = n_src.gpu_va;
            c_req.src_offset = kSrcOff;
            c_req.src_len = kBufBytes;
            c_req.dst_bo_id = n_dst.gpu_va;
            c_req.dst_gpu_va = n_dst.gpu_va;
            c_req.dst_offset = kDstOff;
            c_req.dst_len = kBufBytes;
            c_req.size = kCopyLen;
            gm_native_blit_buf_copy_plan_t c_plan = {};

            gm_native_blit_buf_fill_req_t f_req = {};
            f_req.dst_bo_id = n_fill.gpu_va;
            f_req.dst_gpu_va = n_fill.gpu_va;
            f_req.dst_offset = kFillOff;
            f_req.dst_len = kBufBytes;
            f_req.size = kFillLen;
            f_req.value = kFillByte;
            gm_native_blit_buf_fill_plan_t f_plan = {};

            bool blit_ok =
                gm_native_blit_plan_buf_copy(&c_req, &c_plan) == GM_NATIVE_BLIT_OK &&
                gm_native_blit_plan_buf_fill(&f_req, &f_plan) == GM_NATIVE_BLIT_OK &&
                c_plan.head_bytes == 13ull && c_plan.vec16_bytes == 4080ull && c_plan.tail_bytes == 6ull;

            if (blit_ok) {
                std::vector<gm::native::NativeDispatchSpec> dispatches;
                int p_idx = 0;

                auto push_copy_step = [&](const gm::native::NativeCompiledKernel *k,
                                          uint32_t elem_size,
                                          uint64_t byte_off,
                                          uint64_t bytes,
                                          uint32_t groups) {
                    BlitParamsHost bp = {
                        static_cast<uint32_t>((kSrcOff + byte_off) / elem_size),
                        static_cast<uint32_t>((kDstOff + byte_off) / elem_size),
                        static_cast<uint32_t>(bytes / elem_size),
                        0u,
                    };
                    std::memcpy(n_p[p_idx].cpu, &bp, sizeof(bp));
                    gm::native::NativeDispatchSpec d;
                    d.kernel = k;
                    d.threads[0] = 64u;
                    d.groups[0] = groups;
                    d.buffer_vas = {n_src.gpu_va, n_dst.gpu_va, n_p[p_idx].gpu_va};
                    d.buffer_access_flags = {
                        GM_NATIVE_HAZARD_ACCESS_READ,
                        GM_NATIVE_HAZARD_ACCESS_WRITE,
                        GM_NATIVE_HAZARD_ACCESS_READ,
                    };
                    dispatches.push_back(d);
                    ++p_idx;
                };

                if (c_plan.head_bytes > 0)
                    push_copy_step(&k_copy1, 1u, 0ull, c_plan.head_bytes, c_plan.head_groups);
                if (c_plan.vec16_bytes > 0)
                    push_copy_step(&k_copy16, 16u, c_plan.vec16_offset, c_plan.vec16_bytes, c_plan.vec16_groups);
                if (c_plan.tail_bytes > 0)
                    push_copy_step(&k_copy1, 1u, c_plan.tail_offset, c_plan.tail_bytes, c_plan.tail_groups);

                auto push_fill_step = [&](const gm::native::NativeCompiledKernel *k,
                                          uint32_t elem_size,
                                          uint64_t byte_off,
                                          uint64_t bytes,
                                          uint32_t groups) {
                    BlitParamsHost bp = {
                        0u,
                        static_cast<uint32_t>((kFillOff + byte_off) / elem_size),
                        static_cast<uint32_t>(bytes / elem_size),
                        f_plan.fill_word,
                    };
                    std::memcpy(n_p[p_idx].cpu, &bp, sizeof(bp));
                    gm::native::NativeDispatchSpec d;
                    d.kernel = k;
                    d.threads[0] = 64u;
                    d.groups[0] = groups;
                    d.buffer_vas = {n_fill.gpu_va, n_p[p_idx].gpu_va};
                    d.buffer_access_flags = {
                        GM_NATIVE_HAZARD_ACCESS_WRITE,
                        GM_NATIVE_HAZARD_ACCESS_READ,
                    };
                    dispatches.push_back(d);
                    ++p_idx;
                };

                if (f_plan.head_bytes > 0)
                    push_fill_step(&k_fill1, 1u, 0ull, f_plan.head_bytes, f_plan.head_groups);
                if (f_plan.u32_bytes > 0)
                    push_fill_step(&k_fill32, 4u, f_plan.u32_offset, f_plan.u32_bytes, f_plan.u32_groups);
                if (f_plan.tail_bytes > 0)
                    push_fill_step(&k_fill1, 1u, f_plan.tail_offset, f_plan.tail_bytes, f_plan.tail_groups);

                auto sub = runner.run_dispatches(dispatches);
                blit_ok = sub.ok &&
                          compare_bytes("blit_copy_unaligned", n_dst.cpu, m_dst.contents, kBufBytes) &&
                          compare_bytes("blit_fill_unaligned", n_fill.cpu, m_fill.contents, kBufBytes);
                /* Also verify NativeMetal-AMD Class A nir_builder gm_meta_buffer_copy byte-exactness
                 * on the exact same unaligned offset & length (zero MSL, zero SPIR-V). */
                if (blit_ok) {
                    std::memset(n_dst.cpu, 0xEE, kBufBytes);
                    gm::native::NativeSubmitOptions meta_opts;
                    std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> mcopy = {
                        {n_src.gpu_va + kSrcOff, n_dst.gpu_va + kDstOff, kCopyLen},
                    };
                    auto msub = runner.run_meta_buffer_copies(k_meta_copy, mcopy, meta_opts);
                    blit_ok = msub.ok &&
                              compare_bytes("nir_meta_buffer_copy_unaligned", n_dst.cpu, m_dst.contents, kBufBytes);
                }
            }

            std::printf("[CONFORMANCE 3/3] blit_copy_and_fill (head+vec16+tail, nir_meta_copy & fill canaries): %s\n",
                        blit_ok ? "PASS" : "FAIL");
            if (!blit_ok)
                ++failures;

            for (int i = 0; i < 6; ++i)
                runner.free_buffer(n_p[i]);
            runner.free_buffer(n_src);
            runner.free_buffer(n_dst);
            runner.free_buffer(n_fill);
        }

        runner.shutdown();

        const uint64_t faults_after = query_garnet_irq_faults(faults_found);
        const uint64_t new_faults = (faults_after >= faults_before) ? (faults_after - faults_before) : 0;
        std::printf("\nGarnet IRQ faults: before=%llu after=%llu delta=%llu (found=%d)\n",
                    (unsigned long long)faults_before,
                    (unsigned long long)faults_after,
                    (unsigned long long)new_faults,
                    faults_found ? 1 : 0);

        if (failures > 0 || new_faults > 0) {
            std::fprintf(stderr, "OVERALL FAIL: failures=%d new_faults=%llu\n",
                         failures, (unsigned long long)new_faults);
            return 1;
        }
        std::printf("OVERALL PASS: native compute/blit benchmark and conformance suite clean with 0 IRQ faults\n");
        return 0;
    }
}
