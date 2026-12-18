/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet-native-compute-test.mm - Standalone macOS GFX12 pure-native compute
 * differential runner. Compiles real Metal compute kernels directly through
 * NativeMetal-AMD (AIR -> NIR -> ACO) and executes them on Garnet.kext MES 12.1
 * UMQ via Mesa 27 ac_darwin_*, comparing outputs byte/ULP against the live
 * system Metal device (MTLCreateSystemDefaultDevice) and verifying zero GPU
 * IRQ faults.
 *
 * Zero Vulkan, zero SPIR-V, zero external translation-layer links.
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include "native/gm_native_compute_runner.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

static const char *kMetalShadersSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

kernel void vec_add(device const float *a [[buffer(0)]],
                    device const float *b [[buffer(1)]],
                    device float *dst [[buffer(2)]],
                    uint tid [[thread_position_in_grid]]) {
    dst[tid] = a[tid] + b[tid];
}

kernel void loop_accum(device const float *src [[buffer(0)]],
                       device float *dst [[buffer(1)]],
                       constant uint &count [[buffer(2)]],
                       uint tid [[thread_position_in_grid]]) {
    float acc = 0.0f;
    for (uint i = 0u; i < count; ++i) {
        acc += src[tid + i] * 2.0f;
    }
    dst[tid] = acc;
}

kernel void simd_ballot_kernel(device const float *src [[buffer(0)]],
                               device uint *dst [[buffer(1)]],
                               uint tid [[thread_position_in_grid]],
                               uint lane [[thread_index_in_simdgroup]]) {
    bool pred = (src[tid] > 0.0f) && (lane < 16u);
    simd_vote v = simd_ballot(pred);
    uint64_t bits = static_cast<simd_vote::vote_t>(v);
    dst[tid] = static_cast<uint>(bits & 0xFFFFFFFFull);
}

kernel void spill_stress(device const float *src [[buffer(0)]],
                         device float *dst [[buffer(1)]],
                         constant uint &iters [[buffer(2)]],
                         uint tid [[thread_position_in_grid]]) {
    float priv[48];
    uint base = tid & 15u;
    for (uint i = 0u; i < 48u; ++i) {
        priv[i] = src[(tid + i) & 255u] + float(i) * 0.25f;
    }
    for (uint k = 0u; k < iters; ++k) {
        uint idx = (base + k * 7u) % 48u;
        uint nxt = (idx + 13u) % 48u;
        priv[idx] = priv[idx] * 1.03125f + priv[nxt] * 0.5f;
    }
    float sum = 0.0f;
    for (uint i = 0u; i < 48u; ++i) {
        sum += priv[i];
    }
    dst[tid] = sum;
}

kernel void kcache_prime(constant uint *c_shared [[buffer(0)]],
                         device uint *scratch_out [[buffer(1)]],
                         uint tid [[thread_position_in_grid]]) {
    uint v = c_shared[0] ^ c_shared[1] ^ c_shared[2] ^ c_shared[3];
    scratch_out[tid] = v;
}

kernel void kcache_writer(device uint *shared_buf [[buffer(0)]],
                          constant uint &salt [[buffer(1)]],
                          uint tid [[thread_position_in_grid]]) {
    shared_buf[tid] = salt + tid * 0x101u + 7u;
}

kernel void kcache_reader(constant uint *c_shared [[buffer(0)]],
                          device const uint *d_shared [[buffer(1)]],
                          device uint *dst [[buffer(2)]],
                          uint tid [[thread_position_in_grid]]) {
    uint k_val = c_shared[tid & 3u];
    uint v_val = d_shared[tid];
    dst[tid] = (k_val ^ (v_val * 3u)) + c_shared[0];
}
)MSL";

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

static bool run_metal_oracle_single(id<MTLDevice> dev,
                                    id<MTLLibrary> lib,
                                    const char *fn_name,
                                    uint32_t threads_x,
                                    uint32_t groups_x,
                                    const std::vector<id<MTLBuffer>> &bufs,
                                    std::string &out_err) {
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:fn_name]];
    if (!fn) {
        out_err = std::string("Metal oracle missing function ") + fn_name;
        return false;
    }
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        out_err = std::string("Metal oracle PSO failed: ") + (err ? err.localizedDescription.UTF8String : "?");
        return false;
    }
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    for (size_t i = 0; i < bufs.size(); ++i) {
        [enc setBuffer:bufs[i] offset:0 atIndex:i];
    }
    [enc dispatchThreadgroups:MTLSizeMake(groups_x, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(threads_x, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        out_err = "Metal oracle command buffer did not complete cleanly";
        return false;
    }
    return true;
}

static bool compare_floats(const char *label,
                           const float *actual,
                           const float *expected,
                           size_t count,
                           uint32_t max_ulp,
                           uint32_t &out_max_ulp_seen) {
    out_max_ulp_seen = 0;
    size_t mismatches = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t a_bits = 0, e_bits = 0;
        std::memcpy(&a_bits, &actual[i], 4);
        std::memcpy(&e_bits, &expected[i], 4);
        if (a_bits == e_bits)
            continue;
        if (std::isnan(actual[i]) || std::isnan(expected[i])) {
            ++mismatches;
            if (mismatches <= 4) {
                std::fprintf(stderr, "  [%s] NaN mismatch at %zu: actual=%g expected=%g\n",
                             label, i, actual[i], expected[i]);
            }
            continue;
        }
        int32_t a_ord = (a_bits & 0x80000000u) ? static_cast<int32_t>(0x80000000u - a_bits)
                                               : static_cast<int32_t>(a_bits);
        int32_t e_ord = (e_bits & 0x80000000u) ? static_cast<int32_t>(0x80000000u - e_bits)
                                               : static_cast<int32_t>(e_bits);
        uint32_t ulp = static_cast<uint32_t>(a_ord > e_ord ? (a_ord - e_ord) : (e_ord - a_ord));
        if (ulp > out_max_ulp_seen)
            out_max_ulp_seen = ulp;
        if (ulp > max_ulp) {
            ++mismatches;
            if (mismatches <= 4) {
                std::fprintf(stderr, "  [%s] mismatch at %zu: actual=%.8f (0x%08x) expected=%.8f (0x%08x) ulp=%u\n",
                             label, i, actual[i], a_bits, expected[i], e_bits, ulp);
            }
        }
    }
    return mismatches == 0;
}

static bool compare_u32(const char *label,
                        const uint32_t *actual,
                        const uint32_t *expected,
                        size_t count) {
    size_t mismatches = 0;
    for (size_t i = 0; i < count; ++i) {
        if (actual[i] != expected[i]) {
            ++mismatches;
            if (mismatches <= 4) {
                std::fprintf(stderr, "  [%s] mismatch at %zu: actual=0x%08x expected=0x%08x\n",
                             label, i, actual[i], expected[i]);
            }
        }
    }
    return mismatches == 0;
}

static bool read_file_bytes(const char *path, std::vector<uint8_t> &out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
        return false;
    ifs.seekg(0, std::ios::end);
    const auto sz = ifs.tellg();
    if (sz <= 0)
        return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out.data()), sz));
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *metallib_path = nullptr;
        for (int i = 1; i + 1 < argc; ++i) {
            if (std::strcmp(argv[i], "--metallib") == 0) {
                metallib_path = argv[i + 1];
            }
        }

        bool faults_found = false;
        const uint64_t faults_before = query_garnet_irq_faults(faults_found);

        id<MTLDevice> mtl_dev = MTLCreateSystemDefaultDevice();
        if (!mtl_dev) {
            std::fprintf(stderr, "FAIL: MTLCreateSystemDefaultDevice() returned nil\n");
            return 1;
        }
        std::printf("Oracle Metal device: %s\n", mtl_dev.name.UTF8String);

        NSError *mtl_err = nil;
        id<MTLLibrary> mtl_lib = nil;
        std::vector<uint8_t> external_mtlb;
        if (metallib_path) {
            if (!read_file_bytes(metallib_path, external_mtlb)) {
                std::fprintf(stderr, "FAIL: cannot read --metallib %s\n", metallib_path);
                return 1;
            }
            dispatch_data_t dd = dispatch_data_create(external_mtlb.data(), external_mtlb.size(),
                                                      nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            mtl_lib = [mtl_dev newLibraryWithData:dd error:&mtl_err];
        } else {
            MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
            mtl_lib = [mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:kMetalShadersSource]
                                            options:opts
                                              error:&mtl_err];
        }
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
        std::printf("Native ac_darwin_* device: %s (GC=0x%06x, SE=%u, CU=%u, max_scratch_waves=%u, zero_page=0x%llx)\n",
                    runner.marketing_name().c_str(),
                    runner.gpu_profile().gc_version,
                    runner.gpu_profile().num_se,
                    runner.gpu_profile().num_cu,
                    runner.gpu_profile().max_scratch_waves,
                    (unsigned long long)runner.zero_page_va());

        auto compile_kernel = [&](const char *name,
                                  uint32_t lx,
                                  gm::native::NativeCompiledKernel &out_k) -> bool {
            const uint32_t local_sz[3] = {lx, 1u, 1u};
            if (!external_mtlb.empty()) {
                return runner.compile_metallib(external_mtlb.data(), external_mtlb.size(),
                                               name, local_sz, out_k, err);
            }
            id<MTLFunction> fn = [mtl_lib newFunctionWithName:[NSString stringWithUTF8String:name]];
            NSData *air_bc = extract_function_air_bitcode(fn);
            if (!air_bc || air_bc.length == 0) {
                err = std::string("failed to extract AIR bitcodeData for ") + name;
                return false;
            }
            return runner.compile_air_bitcode(static_cast<const uint8_t *>(air_bc.bytes),
                                              air_bc.length, name, local_sz, out_k, err);
        };

        int failures = 0;

        /* ---- Workload 1: vec_add (Wave64) ---- */
        {
            constexpr uint32_t kN = 1024u;
            gm::native::NativeCompiledKernel k;
            if (!compile_kernel("vec_add", 64u, k)) {
                std::fprintf(stderr, "FAIL [vec_add] compile: %s\n", err.c_str());
                return 1;
            }
            if (k.wave_size != 64u) {
                std::fprintf(stderr, "FAIL [vec_add] expected Wave64, got Wave%u\n", k.wave_size);
                return 1;
            }

            gm::native::NativeBuffer ba, bb, bd;
            if (!runner.alloc_buffer(kN * 4u, true, ba, err) ||
                !runner.alloc_buffer(kN * 4u, true, bb, err) ||
                !runner.alloc_buffer(kN * 4u, true, bd, err)) {
                std::fprintf(stderr, "FAIL [vec_add] alloc: %s\n", err.c_str());
                return 1;
            }
            id<MTLBuffer> ma = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> mb = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> md = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];

            auto *pa = static_cast<float *>(ba.cpu);
            auto *pb = static_cast<float *>(bb.cpu);
            auto *oma = static_cast<float *>(ma.contents);
            auto *omb = static_cast<float *>(mb.contents);
            for (uint32_t i = 0; i < kN; ++i) {
                pa[i] = oma[i] = static_cast<float>(i) * 0.375f - 100.0f;
                pb[i] = omb[i] = static_cast<float>(kN - i) * 0.125f + 3.5f;
            }
            std::memset(bd.cpu, 0, kN * 4u);
            std::memset(md.contents, 0, kN * 4u);

            if (!run_metal_oracle_single(mtl_dev, mtl_lib, "vec_add", 64u, kN / 64u, {ma, mb, md}, err)) {
                std::fprintf(stderr, "FAIL [vec_add] oracle: %s\n", err.c_str());
                return 1;
            }

            gm::native::NativeDispatchSpec disp;
            disp.kernel = &k;
            disp.threads[0] = 64u;
            disp.groups[0] = kN / 64u;
            disp.buffer_vas = {ba.gpu_va, bb.gpu_va, bd.gpu_va};
            auto sub = runner.run_dispatches({disp});
            uint32_t max_ulp = 0;
            bool ok = sub.ok && compare_floats("vec_add", static_cast<const float *>(bd.cpu),
                                               static_cast<const float *>(md.contents), kN, 0u, max_ulp);
            std::printf("[1/5] vec_add       (Wave%u, VGPR=%u, UMQ=%d, seq=0x%llx): %s (max_ulp=%u)\n",
                        k.wave_size, k.num_vgprs, sub.used_umq ? 1 : 0,
                        (unsigned long long)sub.seqno, ok ? "PASS" : "FAIL", max_ulp);
            if (!ok) {
                if (!sub.ok) std::fprintf(stderr, "  submit error: %s\n", sub.error.c_str());
                ++failures;
            }
            runner.free_buffer(ba);
            runner.free_buffer(bb);
            runner.free_buffer(bd);
        }

        /* ---- Workload 2: loop_accum (Wave64 real nir_loop) ---- */
        {
            constexpr uint32_t kN = 512u;
            constexpr uint32_t kCount = 16u;
            gm::native::NativeCompiledKernel k;
            if (!compile_kernel("loop_accum", 64u, k)) {
                std::fprintf(stderr, "FAIL [loop_accum] compile: %s\n", err.c_str());
                return 1;
            }
            if (k.wave_size != 64u) {
                std::fprintf(stderr, "FAIL [loop_accum] expected Wave64, got Wave%u\n", k.wave_size);
                return 1;
            }

            gm::native::NativeBuffer bsrc, bdst, bcnt;
            if (!runner.alloc_buffer((kN + kCount) * 4u, true, bsrc, err) ||
                !runner.alloc_buffer(kN * 4u, true, bdst, err) ||
                !runner.alloc_buffer(64u, true, bcnt, err)) {
                std::fprintf(stderr, "FAIL [loop_accum] alloc: %s\n", err.c_str());
                return 1;
            }
            id<MTLBuffer> msrc = [mtl_dev newBufferWithLength:(kN + kCount) * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> mdst = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> mcnt = [mtl_dev newBufferWithLength:64u options:MTLResourceStorageModeShared];

            auto *ps = static_cast<float *>(bsrc.cpu);
            auto *oms = static_cast<float *>(msrc.contents);
            for (uint32_t i = 0; i < kN + kCount; ++i) {
                ps[i] = oms[i] = static_cast<float>((i * 17u) % 97u) * 0.0625f - 1.5f;
            }
            *static_cast<uint32_t *>(bcnt.cpu) = kCount;
            *static_cast<uint32_t *>(mcnt.contents) = kCount;
            std::memset(bdst.cpu, 0, kN * 4u);
            std::memset(mdst.contents, 0, kN * 4u);

            if (!run_metal_oracle_single(mtl_dev, mtl_lib, "loop_accum", 64u, kN / 64u, {msrc, mdst, mcnt}, err)) {
                std::fprintf(stderr, "FAIL [loop_accum] oracle: %s\n", err.c_str());
                return 1;
            }

            gm::native::NativeDispatchSpec disp;
            disp.kernel = &k;
            disp.threads[0] = 64u;
            disp.groups[0] = kN / 64u;
            disp.buffer_vas = {bsrc.gpu_va, bdst.gpu_va, bcnt.gpu_va};
            auto sub = runner.run_dispatches({disp});
            uint32_t max_ulp = 0;
            bool ok = sub.ok && compare_floats("loop_accum", static_cast<const float *>(bdst.cpu),
                                               static_cast<const float *>(mdst.contents), kN, 0u, max_ulp);
            std::printf("[2/5] loop_accum    (Wave%u, VGPR=%u, UMQ=%d, seq=0x%llx): %s (max_ulp=%u)\n",
                        k.wave_size, k.num_vgprs, sub.used_umq ? 1 : 0,
                        (unsigned long long)sub.seqno, ok ? "PASS" : "FAIL", max_ulp);
            if (!ok) {
                if (!sub.ok) std::fprintf(stderr, "  submit error: %s\n", sub.error.c_str());
                ++failures;
            }
            runner.free_buffer(bsrc);
            runner.free_buffer(bdst);
            runner.free_buffer(bcnt);
        }

        /* ---- Workload 3: simd_ballot (Wave32 simdgroup=32 contract) ---- */
        {
            constexpr uint32_t kN = 512u;
            gm::native::NativeCompiledKernel k;
            if (!compile_kernel("simd_ballot_kernel", 32u, k)) {
                std::fprintf(stderr, "FAIL [simd_ballot] compile: %s\n", err.c_str());
                return 1;
            }
            if (k.wave_size != 32u) {
                std::fprintf(stderr, "FAIL [simd_ballot] expected Wave32, got Wave%u\n", k.wave_size);
                return 1;
            }

            gm::native::NativeBuffer bsrc, bdst;
            if (!runner.alloc_buffer(kN * 4u, true, bsrc, err) ||
                !runner.alloc_buffer(kN * 4u, true, bdst, err)) {
                std::fprintf(stderr, "FAIL [simd_ballot] alloc: %s\n", err.c_str());
                return 1;
            }
            id<MTLBuffer> msrc = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> mdst = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];

            auto *ps = static_cast<float *>(bsrc.cpu);
            auto *oms = static_cast<float *>(msrc.contents);
            for (uint32_t i = 0; i < kN; ++i) {
                float v = (((i * 7u + (i >> 5)) & 3u) == 0u) ? -1.0f : 1.5f;
                ps[i] = oms[i] = v;
            }
            std::memset(bdst.cpu, 0, kN * 4u);
            std::memset(mdst.contents, 0, kN * 4u);

            if (!run_metal_oracle_single(mtl_dev, mtl_lib, "simd_ballot_kernel", 32u, kN / 32u, {msrc, mdst}, err)) {
                std::fprintf(stderr, "FAIL [simd_ballot] oracle: %s\n", err.c_str());
                return 1;
            }

            gm::native::NativeDispatchSpec disp;
            disp.kernel = &k;
            disp.threads[0] = 32u;
            disp.groups[0] = kN / 32u;
            disp.buffer_vas = {bsrc.gpu_va, bdst.gpu_va};
            auto sub = runner.run_dispatches({disp});
            bool ok = sub.ok && compare_u32("simd_ballot", static_cast<const uint32_t *>(bdst.cpu),
                                            static_cast<const uint32_t *>(mdst.contents), kN);
            std::printf("[3/5] simd_ballot   (Wave%u, VGPR=%u, UMQ=%d, seq=0x%llx): %s\n",
                        k.wave_size, k.num_vgprs, sub.used_umq ? 1 : 0,
                        (unsigned long long)sub.seqno, ok ? "PASS" : "FAIL");
            if (!ok) {
                if (!sub.ok) std::fprintf(stderr, "  submit error: %s\n", sub.error.c_str());
                ++failures;
            }
            runner.free_buffer(bsrc);
            runner.free_buffer(bdst);
        }

        /* ---- Workload 4: Forced register spill kernel (GFX12 scratch ring) ---- */
        {
            constexpr uint32_t kN = 256u;
            constexpr uint32_t kIters = 24u;
            gm::native::NativeCompiledKernel k;
            if (!compile_kernel("spill_stress", 64u, k)) {
                std::fprintf(stderr, "FAIL [spill_stress] compile: %s\n", err.c_str());
                return 1;
            }
            if (k.scratch_bytes_per_wave == 0u || (k.rsrc2 & 1u) == 0u) {
                std::fprintf(stderr, "FAIL [spill_stress] expected scratch_bytes_per_wave > 0 and SCRATCH_EN=1, got bpw=%u rsrc2=0x%08x\n",
                             k.scratch_bytes_per_wave, k.rsrc2);
                return 1;
            }

            gm::native::NativeBuffer bsrc, bdst, biters;
            if (!runner.alloc_buffer(kN * 4u, true, bsrc, err) ||
                !runner.alloc_buffer(kN * 4u, true, bdst, err) ||
                !runner.alloc_buffer(64u, true, biters, err)) {
                std::fprintf(stderr, "FAIL [spill_stress] alloc: %s\n", err.c_str());
                return 1;
            }
            id<MTLBuffer> msrc = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> mdst = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> miters = [mtl_dev newBufferWithLength:64u options:MTLResourceStorageModeShared];

            auto *ps = static_cast<float *>(bsrc.cpu);
            auto *oms = static_cast<float *>(msrc.contents);
            for (uint32_t i = 0; i < kN; ++i) {
                ps[i] = oms[i] = static_cast<float>((i * 13u + 5u) % 64u) * 0.125f;
            }
            *static_cast<uint32_t *>(biters.cpu) = kIters;
            *static_cast<uint32_t *>(miters.contents) = kIters;
            std::memset(bdst.cpu, 0, kN * 4u);
            std::memset(mdst.contents, 0, kN * 4u);

            if (!run_metal_oracle_single(mtl_dev, mtl_lib, "spill_stress", 64u, kN / 64u, {msrc, mdst, miters}, err)) {
                std::fprintf(stderr, "FAIL [spill_stress] oracle: %s\n", err.c_str());
                return 1;
            }

            gm::native::NativeDispatchSpec disp;
            disp.kernel = &k;
            disp.threads[0] = 64u;
            disp.groups[0] = kN / 64u;
            disp.buffer_vas = {bsrc.gpu_va, bdst.gpu_va, biters.gpu_va};
            auto sub = runner.run_dispatches({disp});
            uint32_t max_ulp = 0;
            bool ok = sub.ok && sub.scratch_va != 0ull && sub.scratch_tmpring_size != 0u &&
                      compare_floats("spill_stress", static_cast<const float *>(bdst.cpu),
                                     static_cast<const float *>(mdst.contents), kN, 0u, max_ulp);
            std::printf("[4/5] spill_stress  (Wave%u, VGPR=%u, scratch_bpw=%u, tmpring=0x%08x, UMQ=%d, seq=0x%llx): %s (max_ulp=%u)\n",
                        k.wave_size, k.num_vgprs, k.scratch_bytes_per_wave,
                        sub.scratch_tmpring_size, sub.used_umq ? 1 : 0,
                        (unsigned long long)sub.seqno, ok ? "PASS" : "FAIL", max_ulp);
            if (!ok) {
                if (!sub.ok) std::fprintf(stderr, "  submit error: %s\n", sub.error.c_str());
                ++failures;
            }
            runner.free_buffer(bsrc);
            runner.free_buffer(bdst);
            runner.free_buffer(biters);
        }

        /* ---- Workload 5: K$ read-after-GPU-write coherency (prime -> write -> 0x180 L0+GLK -> read) ---- */
        {
            constexpr uint32_t kN = 256u;
            constexpr uint32_t kSalt = 0x22220000u;
            gm::native::NativeCompiledKernel k_prime, k_writer, k_reader;
            if (!compile_kernel("kcache_prime", 64u, k_prime) ||
                !compile_kernel("kcache_writer", 64u, k_writer) ||
                !compile_kernel("kcache_reader", 64u, k_reader)) {
                std::fprintf(stderr, "FAIL [kcache_coherency] compile: %s\n", err.c_str());
                return 1;
            }

            gm::native::NativeBuffer bshared, btmp, bsalt, bdst;
            if (!runner.alloc_buffer(kN * 4u, true, bshared, err) ||
                !runner.alloc_buffer(kN * 4u, true, btmp, err) ||
                !runner.alloc_buffer(64u, true, bsalt, err) ||
                !runner.alloc_buffer(kN * 4u, true, bdst, err)) {
                std::fprintf(stderr, "FAIL [kcache_coherency] alloc: %s\n", err.c_str());
                return 1;
            }

            id<MTLBuffer> mshared = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> mtmp = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];
            id<MTLBuffer> msalt = [mtl_dev newBufferWithLength:64u options:MTLResourceStorageModeShared];
            id<MTLBuffer> mdst = [mtl_dev newBufferWithLength:kN * 4u options:MTLResourceStorageModeShared];

            /* Seed both buffers with initial poison values that kcache_prime will pull into K$. */
            auto *ps = static_cast<uint32_t *>(bshared.cpu);
            auto *oms = static_cast<uint32_t *>(mshared.contents);
            for (uint32_t i = 0; i < kN; ++i) {
                ps[i] = oms[i] = 0xDEAD0000u + i;
            }
            *static_cast<uint32_t *>(bsalt.cpu) = kSalt;
            *static_cast<uint32_t *>(msalt.contents) = kSalt;
            std::memset(bdst.cpu, 0, kN * 4u);
            std::memset(mdst.contents, 0, kN * 4u);

            /* Run 3-dispatch oracle in one Metal command buffer */
            {
                NSError *oerr = nil;
                id<MTLComputePipelineState> p0 = [mtl_dev newComputePipelineStateWithFunction:[mtl_lib newFunctionWithName:@"kcache_prime"] error:&oerr];
                id<MTLComputePipelineState> p1 = [mtl_dev newComputePipelineStateWithFunction:[mtl_lib newFunctionWithName:@"kcache_writer"] error:&oerr];
                id<MTLComputePipelineState> p2 = [mtl_dev newComputePipelineStateWithFunction:[mtl_lib newFunctionWithName:@"kcache_reader"] error:&oerr];
                if (!p0 || !p1 || !p2) {
                    std::fprintf(stderr, "FAIL [kcache_coherency] oracle PSO failed\n");
                    return 1;
                }
                id<MTLCommandQueue> q = [mtl_dev newCommandQueue];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:p0];
                [enc setBuffer:mshared offset:0 atIndex:0];
                [enc setBuffer:mtmp offset:0 atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(kN / 64u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
                [enc setComputePipelineState:p1];
                [enc setBuffer:mshared offset:0 atIndex:0];
                [enc setBuffer:msalt offset:0 atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(kN / 64u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
                [enc setComputePipelineState:p2];
                [enc setBuffer:mshared offset:0 atIndex:0];
                [enc setBuffer:mshared offset:0 atIndex:1];
                [enc setBuffer:mdst offset:0 atIndex:2];
                [enc dispatchThreadgroups:MTLSizeMake(kN / 64u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }

            /* Run 3-dispatch native IB with intra-CB L0+GLK (0x180) barriers between dispatches */
            gm::native::NativeDispatchSpec d0, d1, d2;
            d0.kernel = &k_prime;
            d0.threads[0] = 64u;
            d0.groups[0] = kN / 64u;
            d0.buffer_vas = {bshared.gpu_va, btmp.gpu_va};

            d1.kernel = &k_writer;
            d1.threads[0] = 64u;
            d1.groups[0] = kN / 64u;
            d1.buffer_vas = {bshared.gpu_va, bsalt.gpu_va};

            d2.kernel = &k_reader;
            d2.threads[0] = 64u;
            d2.groups[0] = kN / 64u;
            d2.buffer_vas = {bshared.gpu_va, bshared.gpu_va, bdst.gpu_va};

            auto sub = runner.run_dispatches({d0, d1, d2});
            bool ok = sub.ok && sub.l0_barriers == 2u &&
                      compare_u32("kcache_coherency", static_cast<const uint32_t *>(bdst.cpu),
                                  static_cast<const uint32_t *>(mdst.contents), kN);
            std::printf("[5/5] kcache_coher  (3-disp IB, L0_barriers=%u, UMQ=%d, seq=0x%llx): %s\n",
                        sub.l0_barriers, sub.used_umq ? 1 : 0,
                        (unsigned long long)sub.seqno, ok ? "PASS" : "FAIL");
            if (!ok) {
                if (!sub.ok) std::fprintf(stderr, "  submit error: %s\n", sub.error.c_str());
                ++failures;
            }
            runner.free_buffer(bshared);
            runner.free_buffer(btmp);
            runner.free_buffer(bsalt);
            runner.free_buffer(bdst);
        }

        runner.shutdown();

        const uint64_t faults_after = query_garnet_irq_faults(faults_found);
        const uint64_t new_faults = (faults_after >= faults_before) ? (faults_after - faults_before) : 0;
        std::printf("Garnet IRQ faults: before=%llu after=%llu delta=%llu (found=%d)\n",
                    (unsigned long long)faults_before,
                    (unsigned long long)faults_after,
                    (unsigned long long)new_faults,
                    faults_found ? 1 : 0);

        if (failures > 0 || new_faults > 0) {
            std::fprintf(stderr, "OVERALL FAIL: failures=%d new_faults=%llu\n",
                         failures, (unsigned long long)new_faults);
            return 1;
        }
        std::printf("OVERALL PASS: 5/5 live GFX12 native compute workloads matched Metal oracle 100%% with 0 IRQ faults\n");
        return 0;
    }
}
