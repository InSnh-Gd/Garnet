/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_m4_live.cpp - Standalone process-isolated pure-native macOS
 * GFX12 live GPU execution & differential verification harness for M3, M4a, and
 * M4b directly over Garnet.kext MES 12.1 UMQ (zero m2v, zero Vulkan, zero
 * runtime SPIR-V, zero libvtn).
 *
 * Suites:
 *   1. M3 AI / WMMA + Metal 4 GEMM (FP16/BF16/UINT8/INT8 128x128 & 64x64 exact
 *      FP64 CPU parity + 2048^3 sustained TFLOP/s + host CPU us/dispatch +
 *      Class A Metal 4 mtl4_indirect_threads & arg_summary parity).
 *   2. M3 Baked Zero-SPIR-V FSR 3.1.6 GMNIRB1 Live GPU Execution (Upscaler
 *      prepare_inputs, shading_change with SQ_IMG_SAMP, accumulate, and
 *      OpticalFlow prepare_luma lowered via gm_mesa_lower_fsr3_nir_for_gfx12 ->
 *      ACO -> UMQ with real GFX12 SQ_IMG_RSRC/SQ_IMG_SAMP descriptors).
 *   3. M4a Class A Pure-Native GPU ICB Expansion + Live Execution
 *      (icb_expand_compute executed ON GPU, byte-for-byte parity vs CPU
 *      native_icb_expand_compute_ref for single-chunk & chained multi-chunk
 *      IBs, validated with native_icb_validate_pm4_chain, AND GPU-expanded PM4
 *      IB submitted directly on UMQ with exact compute output verification).
 *   4. M4b Baked Zero-SPIR-V BVH8 GMNIRB1 Live GPU Execution
 *      (rt_instance_transpose Class A + bvh8_leaf Class B Wave64 + bvh8_header
 *      Class B Wave64 deserialized, compiled via ACO Wave64, executed on UMQ,
 *      verified bit-for-bit against CPU reference).
 */
#include "gm_mesa_aco_bridge.h"
#include "gm_nir_meta_compute.h"
#include "native/gm_native_ai_wmma.h"
#include "native/gm_native_compute_runner.h"
#include "native/gm_native_fsr3_layout.h"
#include "native/gm_native_icb.h"
#include "native/gm_native_mtl4.h"
#include "native/gm_native_nir_bundle.h"
#include "native/gm_native_rt_bvh8.h"
#include "native/gm_native_surface.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <sys/resource.h>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

int g_pass = 0;
int g_fail = 0;

#define LIVE_CHECK(cond, msg)                                                                   \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (%s)\n", __func__, __LINE__, (msg), #cond);  \
            ++g_fail;                                                                           \
            return false;                                                                       \
        }                                                                                       \
    } while (0)

double ms_since(Clock::time_point t0, Clock::time_point t1) {
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

double rusage_total_ms(const struct rusage &a, const struct rusage &b) {
    const double u = double(b.ru_utime.tv_sec - a.ru_utime.tv_sec) * 1e3 +
                     double(b.ru_utime.tv_usec - a.ru_utime.tv_usec) * 1e-3;
    const double s = double(b.ru_stime.tv_sec - a.ru_stime.tv_sec) * 1e3 +
                     double(b.ru_stime.tv_usec - a.ru_stime.tv_usec) * 1e-3;
    return u + s;
}

double peak_rss_mb() {
    struct rusage ru = {};
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return double(ru.ru_maxrss) / (1024.0 * 1024.0);
#else
    return double(ru.ru_maxrss) / 1024.0;
#endif
}

/* ---- Exact IEEE-754 <-> FP16 / BF16 helpers ---- */

uint16_t f32_to_bf16(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    if ((u & 0x7FFFFFFFu) > 0x7F800000u)
        return static_cast<uint16_t>((u >> 16) | 0x0040u);
    const uint32_t lsb = (u >> 16) & 1u;
    u += 0x7FFFu + lsb;
    return static_cast<uint16_t>(u >> 16);
}

float bf16_to_f32(uint16_t b) {
    const uint32_t u = static_cast<uint32_t>(b) << 16;
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}

uint16_t f32_to_f16(float f) {
    uint32_t x = 0;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0)
        return static_cast<uint16_t>(sign);
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7C00u);
    const uint32_t round_bit = (mant >> 12) & 1u;
    uint32_t m10 = (mant >> 13) + round_bit;
    if (m10 >= 0x400u) {
        m10 = 0;
        ++exp;
        if (exp >= 31)
            return static_cast<uint16_t>(sign | 0x7C00u);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | m10);
}

float f16_to_f32(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t u = 0;
    if (exp == 0) {
        if (mant == 0) {
            u = sign;
        } else {
            int e = -14;
            while ((mant & 0x400u) == 0) {
                mant <<= 1;
                --e;
            }
            mant &= 0x3FFu;
            u = sign | (static_cast<uint32_t>(e + 127) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        u = sign | 0x7F800000u | (mant << 13);
    } else {
        u = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}

bool upload_aco_shader(gm::native::NativeComputeRunner &runner,
                       const std::string &name,
                       const gm_aco_compiled_shader &compiled,
                       bool uses_simdgroup_32,
                       gm::native::NativeCompiledKernel &out_kernel,
                       std::string &out_error) {
    if (!compiled.ok || compiled.code.empty()) {
        out_error = "ACO compile failed for " + name + ": " + compiled.error;
        return false;
    }
    gm::native::NativeShaderUploadDesc desc{};
    desc.name = name;
    desc.code = compiled.code.data();
    desc.code_dwords = compiled.code.size();
    desc.exec_size_bytes = compiled.exec_size;
    desc.wave_size = compiled.wave_size;
    desc.num_vgprs = compiled.config.num_vgprs;
    desc.num_sgprs = compiled.config.num_sgprs;
    desc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    desc.spilled_vgprs = compiled.config.spilled_vgprs;
    desc.spilled_sgprs = compiled.config.spilled_sgprs;
    desc.float_mode = compiled.config.float_mode;
    desc.lds_bytes = compiled.config.lds_size;
    desc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    desc.wgp_mode = compiled.config.wgp_mode;
    desc.num_user_sgprs = compiled.num_user_sgprs;
    desc.inline_buffer_mask = compiled.inline_buffer_mask;
    desc.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    desc.uses_simdgroup_32 = uses_simdgroup_32;
    desc.uses_grid_tiles = compiled.uses_grid_tiles;
    return runner.upload_compiled_shader(desc, out_kernel, out_error);
}

/* ============================================================================
 * SUITE 1: M3 — Pure-Native AI / WMMA + Metal 4 GEMM & Class A Shaders
 * ============================================================================ */

bool run_suite_m3_wmma_mtl4(gm::native::NativeComputeRunner &runner) {
    using namespace gm::native;
    std::string err;
    const enum radeon_family fam = runner.radeon_info()->family;

    std::printf("\n=== SUITE 1: M3 PURE-NATIVE AI / WMMA + METAL 4 GEMM ===\n");

    struct GemmCase {
        const char        *label;
        gm_wmma_gemm_dtype dt;
        bool               trans_b;
        bool               aligned_64;
        bool               tile_128;
        uint32_t           tile_dim;
        uint32_t           threads_x;
    };
    static constexpr GemmCase kCases[] = {
        {"FP16_NT_128",  GM_WMMA_DTYPE_FP16,  true,  true, true,  128u, 256u},
        {"FP16_NN_128",  GM_WMMA_DTYPE_FP16,  false, true, true,  128u, 256u},
        {"BF16_NT_128",  GM_WMMA_DTYPE_BF16,  true,  true, true,  128u, 256u},
        {"BF16_NN_128",  GM_WMMA_DTYPE_BF16,  false, true, true,  128u, 256u},
        {"UINT8_NT_128", GM_WMMA_DTYPE_UINT8, true,  true, true,  128u, 256u},
        {"UINT8_NN_128", GM_WMMA_DTYPE_UINT8, false, true, true,  128u, 256u},
        {"INT8_NT_128",  GM_WMMA_DTYPE_INT8,  true,  true, true,  128u, 256u},
        {"FP16_NT_64",   GM_WMMA_DTYPE_FP16,  true,  true, false,  64u, 128u},
    };

    for (const auto &gc : kCases) {
        gm_mlx_wmma_nir_key key{};
        key.dtype = gc.dt;
        key.trans_a = false;
        key.trans_b = gc.trans_b;
        key.aligned_64x64x32 = gc.aligned_64;
        key.tile_128x128 = gc.tile_128;
        key.output_fp32 = false;

        gm_meta_compile_options mopts{};
        mopts.record_asm = false;
        gm_aco_compiled_shader compiled = gm_meta_compile_mlx_gemm_wmma(fam, key, mopts);
        NativeCompiledKernel k{};
        LIVE_CHECK(upload_aco_shader(runner, gc.label, compiled, true, k, err), err.c_str());

        /* 1. Exactness parity on 128 x 128 x 128 against CPU FP64 reference */
        constexpr uint32_t M = 128u, N = 128u, K = 128u;
        const bool is_int = (gc.dt == GM_WMMA_DTYPE_INT8 || gc.dt == GM_WMMA_DTYPE_UINT8);
        const uint32_t in_eb = is_int ? 1u : 2u;
        const uint32_t out_eb = is_int ? 4u : 2u;

        NativeBuffer ba{}, bb{}, bd{}, bpc{};
        LIVE_CHECK(runner.alloc_buffer(M * K * in_eb, true, ba, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(K * N * in_eb, true, bb, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(M * N * out_eb, true, bd, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u, true, bpc, err), err.c_str());

        std::vector<double> a_ref(M * K), b_ref(K * N);
        static constexpr float kSmallVals[5] = {-1.0f, -0.5f, 0.0f, 0.5f, 1.0f};
        for (uint32_t i = 0; i < M * K; ++i) {
            if (gc.dt == GM_WMMA_DTYPE_FP16) {
                const uint16_t h = f32_to_f16(kSmallVals[(i * 7 + 3) % 5]);
                static_cast<uint16_t *>(ba.cpu)[i] = h;
                a_ref[i] = double(f16_to_f32(h));
            } else if (gc.dt == GM_WMMA_DTYPE_BF16) {
                const uint16_t b = f32_to_bf16(kSmallVals[(i * 7 + 3) % 5]);
                static_cast<uint16_t *>(ba.cpu)[i] = b;
                a_ref[i] = double(bf16_to_f32(b));
            } else if (gc.dt == GM_WMMA_DTYPE_INT8) {
                const int8_t iv = static_cast<int8_t>(int((i * 7 + 3) % 5) - 2);
                static_cast<int8_t *>(ba.cpu)[i] = iv;
                a_ref[i] = double(iv);
            } else {
                const uint8_t uv = static_cast<uint8_t>((i * 7 + 3) % 5);
                static_cast<uint8_t *>(ba.cpu)[i] = uv;
                a_ref[i] = double(uv);
            }
        }
        for (uint32_t i = 0; i < K * N; ++i) {
            if (gc.dt == GM_WMMA_DTYPE_FP16) {
                const uint16_t h = f32_to_f16(kSmallVals[(i * 11 + 1) % 5]);
                static_cast<uint16_t *>(bb.cpu)[i] = h;
                b_ref[i] = double(f16_to_f32(h));
            } else if (gc.dt == GM_WMMA_DTYPE_BF16) {
                const uint16_t b = f32_to_bf16(kSmallVals[(i * 11 + 1) % 5]);
                static_cast<uint16_t *>(bb.cpu)[i] = b;
                b_ref[i] = double(bf16_to_f32(b));
            } else if (gc.dt == GM_WMMA_DTYPE_INT8) {
                const int8_t iv = static_cast<int8_t>(int((i * 11 + 1) % 5) - 2);
                static_cast<int8_t *>(bb.cpu)[i] = iv;
                b_ref[i] = double(iv);
            } else {
                const uint8_t uv = static_cast<uint8_t>((i * 11 + 1) % 5);
                static_cast<uint8_t *>(bb.cpu)[i] = uv;
                b_ref[i] = double(uv);
            }
        }
        std::memset(bd.cpu, 0, M * N * out_eb);

        NativeWmmaPushParams pc{};
        pc.m = M; pc.n = N; pc.k = K;
        pc.lda = K; pc.ldb = gc.trans_b ? K : N; pc.ldd = N;
        pc.tiles_m = M / gc.tile_dim;
        pc.tiles_n = N / gc.tile_dim;
        std::memcpy(bpc.cpu, &pc, sizeof(pc));

        NativeDispatchSpec ds{};
        ds.kernel = &k;
        ds.threads[0] = gc.threads_x; ds.threads[1] = 1u; ds.threads[2] = 1u;
        ds.groups[0] = N / gc.tile_dim; ds.groups[1] = M / gc.tile_dim; ds.groups[2] = 1u;
        ds.buffer_vas = {ba.gpu_va, bb.gpu_va, bd.gpu_va, bpc.gpu_va};
        auto res = runner.run_dispatches({ds});
        LIVE_CHECK(res.ok && res.used_umq, res.error.c_str());

        double max_err = 0.0;
        for (uint32_t r = 0; r < M; ++r) {
            for (uint32_t c = 0; c < N; ++c) {
                double ref = 0.0;
                for (uint32_t kk = 0; kk < K; ++kk) {
                    const double bv = gc.trans_b ? b_ref[c * K + kk] : b_ref[kk * N + c];
                    ref += a_ref[r * K + kk] * bv;
                }
                double got = 0.0;
                if (gc.dt == GM_WMMA_DTYPE_INT8)
                    got = double(static_cast<const int32_t *>(bd.cpu)[r * N + c]);
                else if (gc.dt == GM_WMMA_DTYPE_UINT8)
                    got = double(static_cast<const uint32_t *>(bd.cpu)[r * N + c]);
                else if (gc.dt == GM_WMMA_DTYPE_BF16)
                    got = double(bf16_to_f32(static_cast<const uint16_t *>(bd.cpu)[r * N + c]));
                else
                    got = double(f16_to_f32(static_cast<const uint16_t *>(bd.cpu)[r * N + c]));
                max_err = std::max(max_err, std::fabs(got - ref));
            }
        }
        runner.free_buffer(ba); runner.free_buffer(bb); runner.free_buffer(bd); runner.free_buffer(bpc);
        const double tol = is_int ? 0.0 : 0.25;
        LIVE_CHECK(max_err <= tol, gc.label);

        /* 2. Sustained 2048^3 GPU-private VRAM throughput + host CPU dispatch overhead */
        constexpr uint32_t BM = 2048u, BN = 2048u, BK = 2048u;
        constexpr uint32_t kIters = 60u;
        NativeBuffer pA{}, pB{}, pD{}, pPC{};
        LIVE_CHECK(runner.alloc_private_buffer(uint64_t(BM) * BK * in_eb, pA, err), err.c_str());
        LIVE_CHECK(runner.alloc_private_buffer(uint64_t(BK) * BN * in_eb, pB, err), err.c_str());
        LIVE_CHECK(runner.alloc_private_buffer(uint64_t(BM) * BN * out_eb, pD, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u, true, pPC, err), err.c_str());

        NativeWmmaPushParams bpc_data{};
        bpc_data.m = BM; bpc_data.n = BN; bpc_data.k = BK;
        bpc_data.lda = BK; bpc_data.ldb = gc.trans_b ? BK : BN; bpc_data.ldd = BN;
        bpc_data.tiles_m = BM / gc.tile_dim; bpc_data.tiles_n = BN / gc.tile_dim;
        std::memcpy(pPC.cpu, &bpc_data, sizeof(bpc_data));

        NativeDispatchSpec bspec{};
        bspec.kernel = &k;
        bspec.threads[0] = gc.threads_x; bspec.threads[1] = 1u; bspec.threads[2] = 1u;
        bspec.groups[0] = BN / gc.tile_dim; bspec.groups[1] = BM / gc.tile_dim; bspec.groups[2] = 1u;
        bspec.buffer_vas = {pA.gpu_va, pB.gpu_va, pD.gpu_va, pPC.gpu_va};
        bspec.buffer_access_flags = {1u, 1u, 2u, 1u};

        NativeSubmitOptions sopts{};
        sopts.skip_start_barrier = true;
        sopts.skip_end_host_barrier = true;

        std::vector<NativeDispatchSpec> warm(15u, bspec);
        auto wres = runner.run_dispatches_ex(warm, sopts);
        LIVE_CHECK(wres.ok, wres.error.c_str());

        std::vector<NativeDispatchSpec> batch(kIters, bspec);
        struct rusage ru0{}, ru1{};
        getrusage(RUSAGE_SELF, &ru0);
        auto t0 = Clock::now();
        auto bres = runner.run_dispatches_ex(batch, sopts);
        auto t1 = Clock::now();
        getrusage(RUSAGE_SELF, &ru1);
        LIVE_CHECK(bres.ok && bres.used_umq, bres.error.c_str());

        const double wall_ms = ms_since(t0, t1);
        const double per_ms = wall_ms / double(kIters);
        const double ops = 2.0 * double(BM) * double(BN) * double(BK);
        const double rate = (ops / (per_ms * 1e-3)) * 1e-12;
        const double cpu_ms = rusage_total_ms(ru0, ru1);
        const double cpu_us_op = (cpu_ms * 1e3) / double(kIters);

        runner.free_buffer(pA); runner.free_buffer(pB); runner.free_buffer(pD); runner.free_buffer(pPC);
        std::printf("M3_WMMA_%-12s: PASS | umq=1 | exact_max_err=%.6f | 2048^3=%.2f %s (%.3f ms/op) | cpu=%.2f us/dispatch | vgpr=%u lds=%u\n",
                    gc.label, max_err, rate, is_int ? "TOPS" : "TFLOP/s", per_ms, cpu_us_op,
                    k.num_vgprs, k.lds_bytes);
        ++g_pass;
    }

    /* Class A Metal 4 mtl4_indirect_threads + arg_summary live silicon parity */
    {
        gm_meta_compile_options mopts{};
        mopts.record_asm = false;
        NativeCompiledKernel k_ind{}, k_sum{};
        LIVE_CHECK(upload_aco_shader(runner, "mtl4_indirect_threads",
                                     gm_meta_compile_mtl4_indirect_threads(fam, mopts), false, k_ind, err),
                   err.c_str());
        LIVE_CHECK(upload_aco_shader(runner, "arg_summary",
                                     gm_meta_compile_arg_summary(fam, mopts), false, k_sum, err),
                   err.c_str());

        NativeBuffer b_pc{}, b_src{}, b_dst{};
        LIVE_CHECK(runner.alloc_buffer(64u, true, b_pc, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u, true, b_src, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u, true, b_dst, err), err.c_str());

        NativeMtl4DispatchThreadsIndirectArgs args{};
        args.threads_per_grid[0] = 1000u; args.threads_per_grid[1] = 33u; args.threads_per_grid[2] = 5u;
        args.threads_per_threadgroup[0] = 64u; args.threads_per_threadgroup[1] = 8u; args.threads_per_threadgroup[2] = 2u;
        std::memcpy(b_src.cpu, &args, sizeof(args));
        std::memset(b_dst.cpu, 0, 64u);

        const uint32_t ov[3] = {0u, 16u, 0u};
        NativeMtl4IndirectExpandPlan plan{};
        LIVE_CHECK(native_mtl4_plan_indirect_threads_expand(b_src.gpu_va, b_dst.gpu_va, ov, plan), "mtl4 plan");
        std::memcpy(b_pc.cpu, &plan.params, sizeof(plan.params));

        NativeDispatchSpec d{};
        d.kernel = &k_ind;
        d.threads[0] = 1u; d.threads[1] = 1u; d.threads[2] = 1u;
        d.groups[0] = 1u; d.groups[1] = 1u; d.groups[2] = 1u;
        d.buffer_vas = {b_pc.gpu_va};
        auto res = runner.run_dispatches({d});
        LIVE_CHECK(res.ok && res.used_umq, res.error.c_str());

        NativeGfx12DispatchIndirectCmd got{};
        std::memcpy(&got, b_dst.cpu, sizeof(got));
        const auto ref = native_mtl4_eval_indirect_threads_ref(args, ov);
        runner.free_buffer(b_pc); runner.free_buffer(b_src); runner.free_buffer(b_dst);
        LIVE_CHECK(got.groups_x == ref.groups_x && got.groups_y == ref.groups_y && got.groups_z == ref.groups_z,
                   "mtl4_indirect_threads exact");
        std::printf("M3_MTL4_INDIRECT    : PASS | umq=1 | groups=(%u,%u,%u) exact=PASS\n",
                    got.groups_x, got.groups_y, got.groups_z);
        ++g_pass;

        /* arg_summary: 64 entries, stride 4 dwords -> copies first dword of each stride */
        constexpr uint32_t kCnt = 64u, kStride = 4u;
        NativeBuffer s_in{}, s_out{}, s_pc{};
        LIVE_CHECK(runner.alloc_buffer(kCnt * kStride * 4u, true, s_in, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(kCnt * 4u, true, s_out, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u, true, s_pc, err), err.c_str());
        auto *in_u32 = static_cast<uint32_t *>(s_in.cpu);
        for (uint32_t i = 0; i < kCnt * kStride; ++i)
            in_u32[i] = 0xA5000000u ^ (i * 0x101u);
        std::memset(s_out.cpu, 0, kCnt * 4u);
        NativeMtl4ArgSummaryParams spc{kCnt, kStride};
        std::memcpy(s_pc.cpu, &spc, sizeof(spc));

        NativeDispatchSpec ds2{};
        ds2.kernel = &k_sum;
        ds2.threads[0] = 64u; ds2.threads[1] = 1u; ds2.threads[2] = 1u;
        ds2.groups[0] = 1u; ds2.groups[1] = 1u; ds2.groups[2] = 1u;
        ds2.buffer_vas = {s_in.gpu_va, s_out.gpu_va, s_pc.gpu_va};
        auto res2 = runner.run_dispatches({ds2});
        LIVE_CHECK(res2.ok && res2.used_umq, res2.error.c_str());
        const auto *out_u32 = static_cast<const uint32_t *>(s_out.cpu);
        uint32_t mismatches = 0u;
        for (uint32_t i = 0; i < kCnt; ++i) {
            if (out_u32[i] != in_u32[i * kStride])
                ++mismatches;
        }
        runner.free_buffer(s_in); runner.free_buffer(s_out); runner.free_buffer(s_pc);
        LIVE_CHECK(mismatches == 0u, "arg_summary exact");
        std::printf("M3_MTL4_ARG_SUMMARY : PASS | umq=1 | count=%u stride=%u mismatches=0\n", kCnt, kStride);
        ++g_pass;
    }

    return true;
}

/* ============================================================================
 * SUITE 2: M3 — Baked Zero-SPIR-V FSR 3.1.6 GMNIRB1 Live GPU Execution
 * ============================================================================ */

struct Fsr3TestTexture {
    gm::native::NativeBuffer        buf{};
    gm::native::NativeSurfaceLayout layout{};
    uint32_t                        desc[8] = {};
    uint32_t                        width = 0u;
    uint32_t                        height = 0u;
    gm::native::PixelFormat         fmt = gm::native::PixelFormat::RGBA16Float;
};

gm::native::PixelFormat map_fsr3_fmt(gm::native::NativeFsr3ImageFormat f) {
    using namespace gm::native;
    switch (f) {
    case NativeFsr3ImageFormat::Rgba32f:    return PixelFormat::RGBA32Float;
    case NativeFsr3ImageFormat::Rgba16f:    return PixelFormat::RGBA16Float;
    case NativeFsr3ImageFormat::R32f:       return PixelFormat::R32Float;
    case NativeFsr3ImageFormat::Rgba8Unorm: return PixelFormat::RGBA8Unorm;
    case NativeFsr3ImageFormat::Rg16f:      return PixelFormat::RG16Float;
    case NativeFsr3ImageFormat::R16f:       return PixelFormat::R16Float;
    case NativeFsr3ImageFormat::Rg8Unorm:   return PixelFormat::RG8Unorm;
    case NativeFsr3ImageFormat::R8Unorm:    return PixelFormat::R8Unorm;
    case NativeFsr3ImageFormat::Rg16Sint:   return PixelFormat::RG16Sint;
    case NativeFsr3ImageFormat::R32Uint:    return PixelFormat::R32Uint;
    case NativeFsr3ImageFormat::R8Uint:     return PixelFormat::R8Uint;
    case NativeFsr3ImageFormat::Undefined:  return PixelFormat::RGBA16Float;
    }
    return PixelFormat::RGBA16Float;
}

bool create_linear_tex2d(gm::native::NativeComputeRunner &runner,
                         const gm::native::NativeSurfaceContext &surf_ctx,
                         uint32_t w,
                         uint32_t h,
                         gm::native::PixelFormat fmt,
                         bool storage_write,
                         Fsr3TestTexture &out,
                         std::string &out_error) {
    using namespace gm::native;
    NativeTextureDesc td{};
    td.texture_type = TextureType::Tex2D;
    td.pixel_format = fmt;
    td.width = w;
    td.height = h;
    td.depth = 1u;
    td.mipmap_levels = 1u;
    td.array_length = 1u;
    td.sample_count = 1u;
    td.linear = true;
    td.allow_dcc = false;
    td.storage_write = storage_write;

    if (!surf_ctx.compute_layout(td, out.layout, out_error))
        return false;
    if (!runner.alloc_buffer(std::max<uint64_t>(out.layout.total_size, 4096ull), true, out.buf, out_error))
        return false;
    std::memset(out.buf.cpu, 0, static_cast<size_t>(out.buf.size));

    NativeTextureViewDesc vd{};
    vd.view_type = TextureType::Tex2D;
    vd.view_format = fmt;
    vd.first_level = 0u;
    vd.level_count = 1u;
    vd.first_layer = 0u;
    vd.layer_count = 1u;
    vd.allow_dcc = false;
    vd.write_compress_enable = false;
    if (!surf_ctx.build_image_descriptor(out.layout, out.buf.gpu_va, vd, out.desc, out_error)) {
        runner.free_buffer(out.buf);
        return false;
    }
    out.width = w;
    out.height = h;
    out.fmt = fmt;
    return true;
}

void fill_fsr3_test_texture(Fsr3TestTexture &tex, const char *binding_name) {
    using namespace gm::native;
    const uint32_t pitch = tex.layout.surf_pitch ? tex.layout.surf_pitch : tex.width;
    const bool is_depth = std::strstr(binding_name, "depth") != nullptr;
    const bool is_mv = std::strstr(binding_name, "motion") != nullptr;
    const bool is_exp = std::strstr(binding_name, "exposure") != nullptr;

    for (uint32_t y = 0; y < tex.height; ++y) {
        for (uint32_t x = 0; x < tex.width; ++x) {
            const uint32_t idx = y * pitch + x;
            const float fx = float(x + 1u) / float(tex.width);
            const float fy = float(y + 1u) / float(tex.height);
            if (tex.fmt == PixelFormat::RGBA16Float) {
                auto *p = static_cast<uint16_t *>(tex.buf.cpu) + idx * 4u;
                p[0] = f32_to_f16(0.25f + 0.5f * fx);
                p[1] = f32_to_f16(0.20f + 0.6f * fy);
                p[2] = f32_to_f16(0.15f + 0.3f * fx * fy);
                p[3] = f32_to_f16(1.0f);
            } else if (tex.fmt == PixelFormat::RG16Float) {
                auto *p = static_cast<uint16_t *>(tex.buf.cpu) + idx * 2u;
                if (is_mv) {
                    p[0] = f32_to_f16(0.005f);
                    p[1] = f32_to_f16(-0.004f);
                } else {
                    p[0] = f32_to_f16(0.35f + 0.25f * fx);
                    p[1] = f32_to_f16(0.10f + 0.20f * fy);
                }
            } else if (tex.fmt == PixelFormat::R32Float) {
                auto *p = static_cast<float *>(tex.buf.cpu);
                p[idx] = is_exp ? 1.0f : (is_depth ? (0.4f + 0.2f * fx) : (0.5f + 0.25f * fy));
            } else if (tex.fmt == PixelFormat::R16Float) {
                auto *p = static_cast<uint16_t *>(tex.buf.cpu);
                p[idx] = f32_to_f16(0.35f + 0.3f * fx);
            } else if (tex.fmt == PixelFormat::R8Unorm || tex.fmt == PixelFormat::R8Uint) {
                auto *p = static_cast<uint8_t *>(tex.buf.cpu);
                p[idx] = static_cast<uint8_t>(40u + ((x + y) & 0x7Fu));
            }
        }
    }
}

/* Standard FidelityFX FSR 3.1.6 Upscaler constant buffer (37 dwords = 148 bytes). */
struct Fsr3UpscalerCb {
    int32_t  iRenderSize[2];
    int32_t  iPreviousFrameRenderSize[2];
    int32_t  iUpscaleSize[2];
    int32_t  iMaxRenderSize[2];
    int32_t  iMaxUpscaleSize[2];
    float    fDeviceToViewDepth[4];
    float    fJitterOffset[2];
    float    fPreviousFrameJitterOffset[2];
    float    fMotionVectorScale[2];
    float    fDownscaleFactor[2];
    float    fMotionVectorJitterCancellation[2];
    float    fTanHalfFOV;
    float    fJitterSequenceLength;
    float    fDeltaTime;
    float    fDeltaPreExposure;
    float    fViewSpaceToMetersFactor;
    float    fFrameIndex;
    float    fVelocityFactor;
    float    fReactivenessScale;
    float    fShadingChangeScale;
    float    fAccumulationAddedPerFrame;
    float    fMinDisocclusionAccumulation;
    float    fReservedTail[2];
};
static_assert(sizeof(Fsr3UpscalerCb) == 148u, "Fsr3UpscalerCb size");

struct Fsr3OpticalFlowCb {
    int32_t  iInputLumaResolution[2];
    int32_t  iPyramidsResolution[2];
    uint32_t uFrameIndex;
    uint32_t uBackbufferTransferFunction;
    float    fMinMaxLuminance[2];
};
static_assert(sizeof(Fsr3OpticalFlowCb) == 32u, "Fsr3OpticalFlowCb size");

bool run_suite_m3_fsr3_live(gm::native::NativeComputeRunner &runner,
                            const std::string &fsr3_bundle_path) {
    using namespace gm::native;
    std::string err;
    std::printf("\n=== SUITE 2: M3 BAKED ZERO-SPIR-V FSR 3.1.6 GMNIRB1 LIVE GPU ===\n");

    struct radeon_info rad_info = *runner.radeon_info();
    nir_shader_compiler_options nir_opts = {};
    ac_nir_set_options(&rad_info.compiler_info, false, &nir_opts);

    /* Load with full SHA-256 + deterministic wire ABI + zero-SPIR-V verification. */
    Gmnirb1Bundle bundle;
    const auto st = bundle.load_from_file(fsr3_bundle_path, 0ull);
    LIVE_CHECK(st == Gmnirb1Status::Ok, gmnirb1_status_name(st));
    const uint64_t expected_wire_abi = gmnirb1_compute_wire_abi_hash(bundle.mesa_commit());
    LIVE_CHECK(expected_wire_abi != 0ull && bundle.mesa_abi_hash() == expected_wire_abi,
               "FSR3 bundle must match deterministic cross-OS wire ABI hash");
    {
        Gmnirb1Bundle bad_b;
        const auto bst = bad_b.load_from_file(fsr3_bundle_path, expected_wire_abi ^ 1ull);
        LIVE_CHECK(bst == Gmnirb1Status::AbiMismatch, "FSR3 bundle must reject ABI mismatch");
    }
    std::printf("M3_FSR3_BUNDLE      : PASS | entries=%zu bundle_abi=0x%016llx wire_abi=0x%016llx commit=%s spirv_magic=0\n",
                bundle.entries().size(),
                static_cast<unsigned long long>(bundle.mesa_abi_hash()),
                static_cast<unsigned long long>(expected_wire_abi),
                bundle.mesa_commit().c_str());

    NativeSurfaceContext surf_ctx;
    LIVE_CHECK(surf_ctx.init_from_radeon_info(runner.radeon_info(), err), err.c_str());

    uint32_t sentinel_t[8] = {};
    LIVE_CHECK(surf_ctx.build_zero_page_image_sentinel(runner.zero_page_va(), sentinel_t, err), err.c_str());

    uint32_t linear_samp[4] = {};
    NativeSamplerDesc sdesc{};
    sdesc.min_filter = SamplerMinMagFilter::Linear;
    sdesc.mag_filter = SamplerMinMagFilter::Linear;
    sdesc.s_address_mode = SamplerAddressMode::ClampToEdge;
    sdesc.t_address_mode = SamplerAddressMode::ClampToEdge;
    sdesc.r_address_mode = SamplerAddressMode::ClampToEdge;
    sdesc.normalized_coords = true;
    LIVE_CHECK(surf_ctx.build_sampler_descriptor(sdesc, linear_samp, err), err.c_str());

    struct Fsr3LivePass {
        const char      *label;
        NativeFsr3Effect effect;
        uint32_t         pass;
        uint32_t         options;
        uint32_t         width;
        uint32_t         height;
    };
    static constexpr Fsr3LivePass kPasses[] = {
        {"UPSCALER_PREPARE_INPUTS", NativeFsr3Effect::Upscaler,    0u, 0x00u, 64u, 64u},
        {"UPSCALER_SHADING_CHANGE", NativeFsr3Effect::Upscaler,    3u, 0x00u, 64u, 64u},
        {"UPSCALER_ACCUMULATE",     NativeFsr3Effect::Upscaler,    7u, 0x00u, 64u, 64u},
        {"OPTICALFLOW_PREP_LUMA",   NativeFsr3Effect::OpticalFlow, 0u, 0x00u, 64u, 64u},
    };

    for (const auto &fp : kPasses) {
        NativeFsr3DispatchPlan plan{};
        const uint32_t tmp_groups[3] = {1u, 1u, 1u};
        LIVE_CHECK(native_fsr3_plan_dispatch(bundle, fp.effect, fp.pass, fp.options, tmp_groups, 0u, plan),
                   fp.label);

        const uint32_t gx = (fp.width + plan.layout.local_size[0] - 1u) / plan.layout.local_size[0];
        const uint32_t gy = (fp.height + plan.layout.local_size[1] - 1u) / plan.layout.local_size[1];
        const uint32_t groups[3] = {std::max(gx, 1u), std::max(gy, 1u), 1u};

        /* Deserialize -> gm_mesa_lower_fsr3_nir_for_gfx12 -> ACO compile */
        nir_shader *nir = gm_mesa_deserialize_nir(plan.nir_entry->nir_data, plan.nir_entry->nir_size,
                                                  &nir_opts, err);
        LIVE_CHECK(nir != nullptr, err.c_str());

        gm_fsr3_stage_table_map stmap{};
        const bool lowered = gm_mesa_lower_fsr3_nir_for_gfx12(nir, stmap, &err);
        if (!lowered) {
            ralloc_free(nir);
            LIVE_CHECK(false, err.c_str());
        }

        /*
         * Fold vulkan_resource_index .binding into src[0] so gm_mesa_aco_descriptors
         * (decode_vulkan_res_index, which reads src[0] as the Stage Table slot) loads
         * the exact T#/S#/UBO slots instead of slot 0 (kExtDescBase = 0x1800).
         */
        nir_foreach_function_impl (impl, nir) {
            nir_builder fb = nir_builder_create(impl);
            bool fchanged = false;
            nir_foreach_block (block, impl) {
                nir_foreach_instr (instr, block) {
                    if (instr->type != nir_instr_type_intrinsic)
                        continue;
                    nir_intrinsic_instr *vri = nir_instr_as_intrinsic(instr);
                    if (vri->intrinsic != nir_intrinsic_vulkan_resource_index)
                        continue;
                    const uint32_t bind = nir_intrinsic_binding(vri);
                    if (bind == 0u)
                        continue;
                    fb.cursor = nir_before_instr(instr);
                    nir_def *folded = nir_iadd_imm(&fb, vri->src[0].ssa, static_cast<int>(bind));
                    nir_src_rewrite(&vri->src[0], folded);
                    nir_intrinsic_set_binding(vri, 0u);
                    fchanged = true;
                }
            }
            if (fchanged)
                nir_progress(true, impl, nir_metadata_control_flow);
        }
        NIR_PASS(_, nir, nir_opt_constant_folding);

        gm_aco_compute_compile_options copts{};
        copts.family = rad_info.family;
        copts.requires_simdgroup_32 = (plan.required_subgroup_size == 32u);
        copts.enable_inline_buffer_sgprs = true;
        copts.record_asm = false;
        gm_aco_compiled_shader compiled = gm_mesa_compile_compute_nir_gfx12(nir, &rad_info, copts);
        ralloc_free(nir);

        NativeCompiledKernel kernel{};
        LIVE_CHECK(upload_aco_shader(runner, plan.nir_entry_name, compiled,
                                     copts.requires_simdgroup_32, kernel, err),
                   err.c_str());

        /* Allocate 8 KiB Stage Binding Table (supports T# @ 1024..5119 & S# @ 5120..5631). */
        NativeBuffer stage_bo{};
        LIVE_CHECK(runner.alloc_buffer(8192u, false, stage_bo, err), err.c_str());
        auto *st_bytes = static_cast<uint8_t *>(stage_bo.cpu);
        std::memset(st_bytes, 0, 8192u);
        for (uint32_t s = 0; s < 32u; ++s) {
            const uint64_t zva = runner.zero_page_va();
            std::memcpy(st_bytes + s * 8u, &zva, 8u);
        }
        const uint32_t grid_dims[3] = {
            plan.layout.local_size[0] * groups[0],
            plan.layout.local_size[1] * groups[1],
            plan.layout.local_size[2] * groups[2],
        };
        std::memcpy(st_bytes + 400u, grid_dims, sizeof(grid_dims));
        std::memcpy(st_bytes + 416u, groups, sizeof(groups));
        for (uint32_t i = 0; i < 128u; ++i)
            std::memcpy(st_bytes + 1024u + i * 32u, sentinel_t, 32u);
        for (uint32_t i = 0; i < 32u; ++i)
            std::memcpy(st_bytes + 5120u + i * 16u, linear_samp, 16u);

        /* Allocate UBOs, SRVs, and UAVs matching GMFL1 layout metadata */
        std::vector<NativeBuffer> ubo_bufs;
        std::vector<Fsr3TestTexture> srvs;
        std::vector<Fsr3TestTexture> uavs;
        std::vector<uint64_t> buf_vas(8u, runner.zero_page_va());

        for (uint32_t bi = 0; bi < plan.layout.binding_count; ++bi) {
            const auto &b = plan.layout.bindings[bi];
            if (b.kind == NativeFsr3DescKind::UniformBuffer) {
                NativeBuffer ub{};
                LIVE_CHECK(runner.alloc_buffer(std::max<uint32_t>(b.constant_bytes, 256u), true, ub, err),
                           err.c_str());
                std::memset(ub.cpu, 0, static_cast<size_t>(ub.size));
                if (std::strcmp(b.name, "cbFSR3Upscaler") == 0) {
                    Fsr3UpscalerCb cb{};
                    cb.iRenderSize[0] = int32_t(fp.width); cb.iRenderSize[1] = int32_t(fp.height);
                    cb.iPreviousFrameRenderSize[0] = int32_t(fp.width); cb.iPreviousFrameRenderSize[1] = int32_t(fp.height);
                    cb.iUpscaleSize[0] = int32_t(fp.width); cb.iUpscaleSize[1] = int32_t(fp.height);
                    cb.iMaxRenderSize[0] = int32_t(fp.width); cb.iMaxRenderSize[1] = int32_t(fp.height);
                    cb.iMaxUpscaleSize[0] = int32_t(fp.width); cb.iMaxUpscaleSize[1] = int32_t(fp.height);
                    cb.fDeviceToViewDepth[0] = 0.0f; cb.fDeviceToViewDepth[1] = 1.0f;
                    cb.fDeviceToViewDepth[2] = 0.1f; cb.fDeviceToViewDepth[3] = 1.0f;
                    cb.fJitterOffset[0] = 0.0f; cb.fJitterOffset[1] = 0.0f;
                    cb.fMotionVectorScale[0] = 1.0f; cb.fMotionVectorScale[1] = 1.0f;
                    cb.fDownscaleFactor[0] = 1.0f; cb.fDownscaleFactor[1] = 1.0f;
                    cb.fTanHalfFOV = 0.57735f;
                    cb.fJitterSequenceLength = 8.0f;
                    cb.fDeltaTime = 16.666f;
                    cb.fDeltaPreExposure = 1.0f;
                    cb.fViewSpaceToMetersFactor = 1.0f;
                    cb.fFrameIndex = 2.0f;
                    cb.fVelocityFactor = 1.0f;
                    cb.fReactivenessScale = 1.0f;
                    cb.fShadingChangeScale = 1.0f;
                    cb.fAccumulationAddedPerFrame = 0.25f;
                    cb.fMinDisocclusionAccumulation = -0.333f;
                    std::memcpy(ub.cpu, &cb, sizeof(cb));
                } else if (std::strcmp(b.name, "cbOF") == 0) {
                    Fsr3OpticalFlowCb cb{};
                    cb.iInputLumaResolution[0] = int32_t(fp.width);
                    cb.iInputLumaResolution[1] = int32_t(fp.height);
                    cb.iPyramidsResolution[0] = int32_t(fp.width);
                    cb.iPyramidsResolution[1] = int32_t(fp.height);
                    cb.uFrameIndex = 1u;
                    cb.uBackbufferTransferFunction = 0u;
                    cb.fMinMaxLuminance[0] = 0.0f;
                    cb.fMinMaxLuminance[1] = 100.0f;
                    std::memcpy(ub.cpu, &cb, sizeof(cb));
                }
                const uint32_t buf_slot = (b.slot >= 128u) ? (b.slot - 128u) : b.slot;
                if (buf_slot < buf_vas.size())
                    buf_vas[buf_slot] = ub.gpu_va;
                if (buf_slot < 31u)
                    std::memcpy(st_bytes + buf_slot * 8u, &ub.gpu_va, 8u);
                ubo_bufs.push_back(ub);
            } else if (b.kind == NativeFsr3DescKind::SampledImage) {
                PixelFormat pf = PixelFormat::RGBA16Float;
                if (std::strstr(b.name, "depth") != nullptr || std::strstr(b.name, "exposure") != nullptr)
                    pf = PixelFormat::R32Float;
                else if (std::strstr(b.name, "motion") != nullptr || std::strstr(b.name, "spd_mips") != nullptr)
                    pf = PixelFormat::RG16Float;
                else if (std::strstr(b.name, "luma") != nullptr)
                    pf = PixelFormat::R16Float;
                Fsr3TestTexture tex{};
                LIVE_CHECK(create_linear_tex2d(runner, surf_ctx, fp.width, fp.height, pf, false, tex, err),
                           err.c_str());
                fill_fsr3_test_texture(tex, b.name);
                if (b.slot < 128u)
                    std::memcpy(st_bytes + 1024u + b.slot * 32u, tex.desc, 32u);
                srvs.push_back(std::move(tex));
            } else if (b.kind == NativeFsr3DescKind::StorageImage) {
                PixelFormat pf = map_fsr3_fmt(b.storage_format);
                Fsr3TestTexture tex{};
                LIVE_CHECK(create_linear_tex2d(runner, surf_ctx, fp.width, fp.height, pf, true, tex, err),
                           err.c_str());
                if (b.slot < 128u)
                    std::memcpy(st_bytes + 1024u + b.slot * 32u, tex.desc, 32u);
                uavs.push_back(std::move(tex));
            } else if (b.kind == NativeFsr3DescKind::Sampler) {
                const uint32_t s_idx = (b.slot >= 192u) ? (b.slot - 192u) : b.slot;
                if (s_idx < 32u)
                    std::memcpy(st_bytes + 5120u + s_idx * 16u, linear_samp, 16u);
            }
        }

        NativeDispatchSpec ds{};
        ds.kernel = &kernel;
        ds.threads[0] = plan.layout.local_size[0];
        ds.threads[1] = plan.layout.local_size[1];
        ds.threads[2] = plan.layout.local_size[2];
        ds.groups[0] = groups[0];
        ds.groups[1] = groups[1];
        ds.groups[2] = groups[2];
        ds.custom_stage_table_va = stage_bo.gpu_va;
        ds.buffer_vas = buf_vas;

        /* Execute pass TWICE to prove both finite non-zero output AND exact determinism */
        auto r1 = runner.run_dispatches({ds});
        LIVE_CHECK(r1.ok && r1.used_umq, r1.error.c_str());

        std::vector<std::vector<uint8_t>> snap1;
        uint64_t nonzero_elems = 0u;
        uint64_t nonfinite_elems = 0u;
        for (const auto &u : uavs) {
            const size_t nbytes = static_cast<size_t>(std::min<uint64_t>(u.layout.total_size, u.buf.size));
            snap1.emplace_back(static_cast<const uint8_t *>(u.buf.cpu),
                               static_cast<const uint8_t *>(u.buf.cpu) + nbytes);
            if (u.fmt == PixelFormat::RGBA16Float || u.fmt == PixelFormat::RG16Float || u.fmt == PixelFormat::R16Float) {
                const auto *h = static_cast<const uint16_t *>(u.buf.cpu);
                for (size_t i = 0; i < nbytes / 2u; ++i) {
                    const float v = f16_to_f32(h[i]);
                    if (!std::isfinite(v)) ++nonfinite_elems;
                    else if (v != 0.0f) ++nonzero_elems;
                }
            } else if (u.fmt == PixelFormat::R32Float || u.fmt == PixelFormat::RGBA32Float) {
                const auto *f = static_cast<const float *>(u.buf.cpu);
                for (size_t i = 0; i < nbytes / 4u; ++i) {
                    if (!std::isfinite(f[i])) ++nonfinite_elems;
                    else if (f[i] != 0.0f) ++nonzero_elems;
                }
            } else {
                const auto *b8 = static_cast<const uint8_t *>(u.buf.cpu);
                for (size_t i = 0; i < nbytes; ++i)
                    if (b8[i] != 0u) ++nonzero_elems;
            }
            std::memset(u.buf.cpu, 0, nbytes);
        }

        auto r2 = runner.run_dispatches({ds});
        LIVE_CHECK(r2.ok && r2.used_umq, r2.error.c_str());

        uint64_t det_mismatches = 0u;
        for (size_t ui = 0; ui < uavs.size(); ++ui) {
            const size_t nbytes = snap1[ui].size();
            if (std::memcmp(snap1[ui].data(), uavs[ui].buf.cpu, nbytes) != 0)
                ++det_mismatches;
        }

        for (auto &ub : ubo_bufs) runner.free_buffer(ub);
        for (auto &t : srvs) runner.free_buffer(t.buf);
        for (auto &t : uavs) runner.free_buffer(t.buf);
        runner.free_buffer(stage_bo);

        LIVE_CHECK(nonfinite_elems == 0u, "FSR3 GPU output must be 100% finite");
        LIVE_CHECK(nonzero_elems > 0u, "FSR3 GPU output must be non-zero");
        LIVE_CHECK(det_mismatches == 0u, "FSR3 GPU output must be deterministic");
        std::printf("M3_FSR3_%-24s: PASS | umq=1 | entry=%s w%u vgpr=%u | uavs=%zu nonzero=%llu nonfinite=0 det_match=1\n",
                    fp.label, plan.nir_entry_name.c_str(), kernel.wave_size, kernel.num_vgprs,
                    uavs.size(), static_cast<unsigned long long>(nonzero_elems));
        ++g_pass;
    }

    surf_ctx.shutdown();
    return true;
}

/* ============================================================================
 * SUITE 3: M4a — Class A Pure-Native GPU ICB Expansion + Live PM4 Execution
 * ============================================================================ */

bool run_suite_m4a_icb_live(gm::native::NativeComputeRunner &runner) {
    using namespace gm::native;
    std::string err;
    const enum radeon_family fam = runner.radeon_info()->family;
    std::printf("\n=== SUITE 3: M4a CLASS A PURE-NATIVE GPU ICB EXPANSION + LIVE EXECUTION ===\n");

    /* 1. Compile Class A pure nir_builder icb_expand_compute + target compute kernel (arg_summary) */
    gm_meta_compile_options mopts{};
    mopts.record_asm = false;
    NativeCompiledKernel k_expand{}, k_target{};
    LIVE_CHECK(upload_aco_shader(runner, "icb_expand_compute",
                                 gm_meta_compile_icb_expand_compute(fam, mopts), false, k_expand, err),
               err.c_str());
    LIVE_CHECK(upload_aco_shader(runner, "icb_target_arg_summary",
                                 gm_meta_compile_arg_summary(fam, mopts), false, k_target, err),
               err.c_str());

    const uint32_t kSlots = 6u;
    const uint32_t kElemCnt = 64u;
    const uint32_t kStrideDw = 4u;

    /* Allocate 3 distinct target workloads (input/output/params) for active ICB slots 0, 2, 5 */
    NativeBuffer t_in[3]{}, t_out[3]{}, t_pc[3]{};
    for (int i = 0; i < 3; ++i) {
        LIVE_CHECK(runner.alloc_buffer(kElemCnt * kStrideDw * 4u, true, t_in[i], err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(kElemCnt * 4u, true, t_out[i], err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u, true, t_pc[i], err), err.c_str());
        auto *in_p = static_cast<uint32_t *>(t_in[i].cpu);
        for (uint32_t j = 0; j < kElemCnt * kStrideDw; ++j)
            in_p[j] = (0x5A000000u + uint32_t(i) * 0x01000000u) | (j * 17u + 3u);
        std::memset(t_out[i].cpu, 0, kElemCnt * 4u);
        NativeMtl4ArgSummaryParams sp{kElemCnt, kStrideDw};
        std::memcpy(t_pc[i].cpu, &sp, sizeof(sp));
    }

    /* Populate read-only Compute PSO Mirror table */
    NativeBuffer pso_bo{}, slots_bo{}, params_bo{}, parent_bo{}, stage_bo{};
    LIVE_CHECK(runner.alloc_buffer(4096u, true, pso_bo, err), err.c_str());
    LIVE_CHECK(runner.alloc_buffer(kSlots * sizeof(NativeIcbComputeSlot), true, slots_bo, err), err.c_str());
    LIVE_CHECK(runner.alloc_buffer(4096u, true, params_bo, err), err.c_str());
    LIVE_CHECK(runner.alloc_buffer(4096u, true, parent_bo, err), err.c_str());
    LIVE_CHECK(runner.alloc_buffer(kSlots * kNativeIcbStageTableStrideBytes, true, stage_bo, err), err.c_str());
    std::memset(pso_bo.cpu, 0, 4096u);
    std::memset(slots_bo.cpu, 0, static_cast<size_t>(slots_bo.size));
    std::memset(parent_bo.cpu, 0, 4096u);
    std::memset(stage_bo.cpu, 0, static_cast<size_t>(stage_bo.size));

    const uint32_t target_waves = (64u + k_target.wave_size - 1u) / k_target.wave_size;
    const uint32_t target_limits = gm_native_derive_compute_resource_limits(&runner.gpu_profile(), target_waves, 0u);

    NativeIcbComputePsoMirror pso{};
    pso.code_va = k_target.code_va;
    pso.rsrc1 = k_target.rsrc1;
    pso.rsrc2 = k_target.rsrc2;
    pso.rsrc3 = k_target.rsrc3;
    pso.compute_resource_limits = target_limits;
    pso.wave_size = k_target.wave_size;
    pso.num_user_sgprs = k_target.num_user_sgprs;
    pso.inline_buffer_mask = k_target.inline_buffer_mask;
    pso.max_lds_bytes = GM_NATIVE_GFX12_MAX_LDS_BYTES;
    pso.default_threads[0] = 64u; pso.default_threads[1] = 1u; pso.default_threads[2] = 1u;
    pso.flags = NATIVE_ICB_PSO_FLAG_VALID;
    pso.elf_e_flags = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    LIVE_CHECK(native_icb_validate_compute_pso_mirror(runner.gpu_profile(), pso) == NativeIcbStatus::Ok,
               "validate compute PSO mirror");
    std::memcpy(pso_bo.cpu, &pso, sizeof(pso));

    /* Populate 6 ICB compute slots: active, empty, active+barrier(DispatchThreads), disabled, OOB PSO, active+barrier */
    std::vector<NativeIcbComputeSlot> h_slots(kSlots);
    auto fill_active_slot = [&](NativeIcbComputeSlot &s, int w_idx, NativeIcbComputeKind kind,
                                uint32_t gx, uint32_t extra_flags) {
        s.kind = static_cast<uint32_t>(kind);
        s.flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET | extra_flags;
        s.pso_id = 0u;
        s.kernel_bind_mask = 0x7u;
        s.grid_size[0] = gx; s.grid_size[1] = 1u; s.grid_size[2] = 1u;
        s.threadgroup_size[0] = 64u; s.threadgroup_size[1] = 1u; s.threadgroup_size[2] = 1u;
        s.kernel_buffer_vas[0] = t_in[w_idx].gpu_va;
        s.kernel_buffer_vas[1] = t_out[w_idx].gpu_va;
        s.kernel_buffer_vas[2] = t_pc[w_idx].gpu_va;
    };
    fill_active_slot(h_slots[0], 0, NativeIcbComputeKind::ConcurrentDispatch, 1u, 0u);
    h_slots[1].kind = static_cast<uint32_t>(NativeIcbComputeKind::Empty);
    fill_active_slot(h_slots[2], 1, NativeIcbComputeKind::ConcurrentDispatchThreads, 64u, NATIVE_ICB_SLOT_FLAG_BARRIER);
    h_slots[3].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    h_slots[3].flags = NATIVE_ICB_SLOT_FLAG_DISABLED;
    h_slots[4].kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    h_slots[4].flags = NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    h_slots[4].pso_id = 99u; /* OOB -> fail-closed NOP */
    h_slots[4].grid_size[0] = 1u; h_slots[4].grid_size[1] = 1u; h_slots[4].grid_size[2] = 1u;
    h_slots[4].threadgroup_size[0] = 64u; h_slots[4].threadgroup_size[1] = 1u; h_slots[4].threadgroup_size[2] = 1u;
    fill_active_slot(h_slots[5], 2, NativeIcbComputeKind::ConcurrentDispatch, 1u, NATIVE_ICB_SLOT_FLAG_BARRIER);
    std::memcpy(slots_bo.cpu, h_slots.data(), kSlots * sizeof(NativeIcbComputeSlot));

    /* Test both single-chunk (max_per_ib=6) AND multi-chunk chained (max_per_ib=3 -> 2 chunks) */
    for (uint32_t max_per_ib : {6u, 3u}) {
        const bool is_chained = (max_per_ib < kSlots);
        NativeBuffer out_ib_bo{};
        LIVE_CHECK(runner.alloc_exec_buffer(16384u, false, out_ib_bo, err), err.c_str());
        std::memset(out_ib_bo.cpu, 0xCC, static_cast<size_t>(out_ib_bo.size));
        for (int i = 0; i < 3; ++i)
            std::memset(t_out[i].cpu, 0, kElemCnt * 4u);

        NativeIcbExpandPlanRequest req{};
        req.flags = NATIVE_ICB_FLAG_NONE;
        req.direct_location = 0u;
        req.direct_length = kSlots;
        req.max_commands = kSlots;
        req.max_commands_per_ib = max_per_ib;
        req.pso_table_count = 1u;
        req.allowed_cmd_mask = NATIVE_ICB_CMD_MASK_COMPUTE;
        req.icb_slots_va = slots_bo.gpu_va;
        req.icb_slots_bytes = slots_bo.size;
        req.pso_table_va = pso_bo.gpu_va;
        req.pso_table_bytes = sizeof(NativeIcbComputePsoMirror);
        req.out_ib_base_va = out_ib_bo.gpu_va;
        req.out_ib_budget_bytes = out_ib_bo.size;
        req.out_stage_table_base_va = stage_bo.gpu_va;
        req.out_stage_table_bytes = stage_bo.size;
        req.zero_page_va = runner.zero_page_va();

        NativeIcbExpandDispatchPlan eplan{};
        const auto pst = native_icb_plan_compute_expand(runner.gpu_profile(), req, eplan);
        LIVE_CHECK(pst == NativeIcbStatus::Ok, native_icb_status_name(pst));
        std::memcpy(params_bo.cpu, &eplan.params, sizeof(eplan.params));

        /* 2. Run icb_expand_compute ON THE LIVE RX 9060 XT GPU */
        NativeDispatchSpec exp_d{};
        exp_d.kernel = &k_expand;
        exp_d.threads[0] = eplan.threads[0]; exp_d.threads[1] = 1u; exp_d.threads[2] = 1u;
        exp_d.groups[0] = eplan.groups[0];   exp_d.groups[1] = 1u;  exp_d.groups[2] = 1u;
        exp_d.buffer_vas = {params_bo.gpu_va, parent_bo.gpu_va};
        auto eres = runner.run_dispatches({exp_d});
        LIVE_CHECK(eres.ok && eres.used_umq, eres.error.c_str());

        /* 3. Compute CPU reference & verify 100% BYTE-FOR-BYTE parity across every chunk */
        NativeIcbExpandResult ref_res{};
        const auto rst = native_icb_expand_compute_ref(
            runner.gpu_profile(), eplan.params, h_slots.data(), h_slots.size(),
            &pso, 1u, nullptr, nullptr, 0u, ref_res);
        LIVE_CHECK(rst == NativeIcbStatus::Ok, native_icb_status_name(rst));
        LIVE_CHECK(ref_res.chunks.size() == eplan.ib_chunk_count, "chunk count match");

        std::vector<NativeIcbIbChunk> gpu_chunks = ref_res.chunks;
        uint32_t total_dw_checked = 0u;
        uint32_t dw_mismatches = 0u;
        for (size_t ci = 0; ci < ref_res.chunks.size(); ++ci) {
            const uint64_t byte_off = uint64_t(ci) * eplan.ib_chunk_stride_bytes;
            const auto *gpu_dw = reinterpret_cast<const uint32_t *>(
                static_cast<const uint8_t *>(out_ib_bo.cpu) + byte_off);
            const auto &ref_dw = ref_res.chunks[ci].dwords;
            gpu_chunks[ci].dwords.assign(gpu_dw, gpu_dw + ref_dw.size());
            for (size_t wi = 0; wi < ref_dw.size(); ++wi) {
                ++total_dw_checked;
                if (gpu_dw[wi] != ref_dw[wi]) {
                    if (dw_mismatches < 8u) {
                        std::fprintf(stderr, "ICB PM4 mismatch chunk=%zu dw=%zu gpu=0x%08x ref=0x%08x\n",
                                     ci, wi, gpu_dw[wi], ref_dw[wi]);
                    }
                    ++dw_mismatches;
                }
            }
        }
        LIVE_CHECK(dw_mismatches == 0u, "GPU vs CPU ICB PM4 byte-for-byte parity");

        NativeIcbPm4ValidationStats vstats{};
        const auto vst = native_icb_validate_pm4_chain(
            gpu_chunks, false, out_ib_bo.size, &pso, 1u, nullptr, 0u, &vstats);
        LIVE_CHECK(vst == NativeIcbStatus::Ok, native_icb_status_name(vst));

        /* 4. Submit GPU-expanded PM4 IB directly on RX 9060 XT UMQ & verify compute outputs! */
        auto xres = runner.run_external_compute_ib(
            gpu_chunks[0].gpu_va, gpu_chunks[0].len_dw, k_target.scratch_bytes_per_wave);
        LIVE_CHECK(xres.ok && xres.used_umq, xres.error.c_str());

        uint32_t out_mismatches = 0u;
        for (int i = 0; i < 3; ++i) {
            const auto *in_p = static_cast<const uint32_t *>(t_in[i].cpu);
            const auto *out_p = static_cast<const uint32_t *>(t_out[i].cpu);
            for (uint32_t j = 0; j < kElemCnt; ++j) {
                if (out_p[j] != in_p[j * kStrideDw])
                    ++out_mismatches;
            }
        }
        runner.free_buffer(out_ib_bo);
        LIVE_CHECK(out_mismatches == 0u, "GPU-expanded ICB compute output exact");

        std::printf("M4a_ICB_%-12s: PASS | umq=1 | chunks=%zu dwords=%u parity_err=0 | dispatches=%u nops=%u chains=%u | exec_out_err=0\n",
                    is_chained ? "CHAINED_2IB" : "SINGLE_IB",
                    gpu_chunks.size(), total_dw_checked,
                    vstats.dispatch_pkts, vstats.nop_pkts, vstats.chain_pkts);
        ++g_pass;
    }

    for (int i = 0; i < 3; ++i) {
        runner.free_buffer(t_in[i]);
        runner.free_buffer(t_out[i]);
        runner.free_buffer(t_pc[i]);
    }
    runner.free_buffer(pso_bo);
    runner.free_buffer(slots_bo);
    runner.free_buffer(params_bo);
    runner.free_buffer(parent_bo);
    runner.free_buffer(stage_bo);
    return true;
}

/* ============================================================================
 * SUITE 4: M4b — Baked Zero-SPIR-V BVH8 GMNIRB1 Live GPU Execution
 * ============================================================================ */

bool lower_push_constants_to_s2_s3(nir_shader *nir, struct ac_arg push_va_arg) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_intrinsic)
                    continue;
                nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
                if (intrin->intrinsic != nir_intrinsic_load_push_constant)
                    continue;
                b.cursor = nir_before_instr(instr);
                nir_def *base_va = nir_pack_64_2x32(
                    &b, nir_load_scalar_arg_amd(&b, 2u, .base = push_va_arg.arg_index));
                nir_def *off32 = nir_iadd_imm(&b, intrin->src[0].ssa, nir_intrinsic_base(intrin));
                nir_def *addr = nir_iadd(&b, base_va, nir_u2u64(&b, off32));
                nir_def *val = nir_load_global(&b, intrin->def.num_components,
                                               intrin->def.bit_size, addr, .align_mul = 4);
                nir_def_rewrite_uses(&intrin->def, val);
                nir_instr_remove(instr);
                progress = true;
            }
        }
        if (progress)
            nir_progress(true, impl, nir_metadata_control_flow);
    }
    return progress;
}

bool lower_shader_clock_zero(nir_shader *nir) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_intrinsic)
                    continue;
                nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
                if (intrin->intrinsic == nir_intrinsic_shader_clock) {
                    b.cursor = nir_before_instr(instr);
                    nir_def *z = nir_imm_zero(&b, intrin->def.num_components, intrin->def.bit_size);
                    nir_def_rewrite_uses(&intrin->def, z);
                    nir_instr_remove(instr);
                    progress = true;
                }
            }
        }
        if (progress)
            nir_progress(true, impl, nir_metadata_control_flow);
    }
    return progress;
}

bool compile_bvh8_entry(gm::native::NativeComputeRunner &runner,
                        const gm::native::Gmnirb1EntryView *entry,
                        gm::native::NativeCompiledKernel &out_kernel,
                        std::string &out_error) {
    const struct radeon_info rad_info = *runner.radeon_info();
    nir_shader_compiler_options nir_opts = {};
    ac_nir_set_options(&rad_info.compiler_info, false, &nir_opts);

    nir_shader *nir = gm_mesa_deserialize_nir(entry->nir_data, entry->nir_size, &nir_opts, out_error);
    if (!nir)
        return false;

    gm_gfx12_compute_args gargs = {};
    if (!gm_mesa_build_gfx12_compute_args(nir, &rad_info, /*enable_inline_buffers=*/false, &gargs)) {
        ralloc_free(nir);
        out_error = "gm_mesa_build_gfx12_compute_args failed for " + entry->name;
        return false;
    }

    NIR_PASS(_, nir, lower_push_constants_to_s2_s3, gargs.tier2_heap_va);
    NIR_PASS(_, nir, lower_shader_clock_zero);
    gm_mesa_lower_stage_table_descriptors_ex(nir, &gargs, 0u);
    NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
             glsl_get_natural_size_align_bytes);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global, nir_address_format_64bit_global);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
    NIR_PASS(_, nir, nir_split_struct_vars,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp));
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_opt_dce);

    const bool require_w64 = (entry->flags & gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64) != 0u;
    if (require_w64) {
        nir->info.min_subgroup_size = 64u;
        nir->info.max_subgroup_size = 64u;
        nir->info.api_subgroup_size = 64u;
    }

    gm_aco_compute_compile_options copts{};
    copts.family = rad_info.family;
    copts.requires_simdgroup_32 = false;
    copts.gfx12_cs_divergent_wave32 = false;
    copts.gfx12_cs_private_stack_opt = true;
    copts.enable_inline_buffer_sgprs = false;
    copts.record_asm = false;

    gm_aco_compiled_shader compiled = gm_mesa_compile_compute_nir(nir, &rad_info, &gargs.ac, copts);
    ralloc_free(nir);
    if (!compiled.ok) {
        out_error = "ACO compile failed for " + entry->name + ": " + compiled.error;
        return false;
    }
    if (require_w64 && compiled.wave_size != 64u) {
        out_error = "expected Wave64 for " + entry->name;
        return false;
    }
    compiled.num_user_sgprs = gargs.num_user_sgprs;
    compiled.inline_buffer_mask = 0u;
    return upload_aco_shader(runner, entry->name, compiled, false, out_kernel, out_error);
}

/* Exact Mesa BVH8 ABI mirrors for live GPU differential verification */
struct Bvh8VkIrHeader {
    int32_t  min_bounds[3];
    int32_t  max_bounds[3];
    uint32_t active_leaf_count;
    uint32_t tmp_active_leaf_count;
    uint32_t ir_internal_node_count;
    uint32_t dispatch_size_y;
    uint32_t dispatch_size_z;
    uint32_t sync_data[8];
    uint32_t dst_node_offset;
    uint32_t dst_leaf_node_offset;
    uint32_t driver_internal[6];
};
static_assert(sizeof(Bvh8VkIrHeader) == 108u, "vk_ir_header size");

struct Bvh8GeomData {
    uint64_t data;
    uint64_t indices;
    uint64_t transform;
    uint32_t geometry_id;
    uint32_t geometry_type;
    uint32_t first_id;
    uint32_t stride;
    uint32_t vertex_format;
    uint32_t index_format;
};
static_assert(sizeof(Bvh8GeomData) == 48u, "vk_bvh_geometry_data size");

struct Bvh8LeafArgs {
    uint64_t     bvh;
    uint64_t     header;
    uint64_t     ids;
    Bvh8GeomData geom_data;
};
static_assert(sizeof(Bvh8LeafArgs) == 72u, "leaf_args size");

struct Bvh8IrTriangleNode {
    float    aabb_min[3];
    float    aabb_max[3];
    float    coords[3][3];
    uint32_t triangle_id;
    uint32_t geometry_id_and_flags;
};
static_assert(sizeof(Bvh8IrTriangleNode) == 68u, "vk_ir_triangle_node size");

struct Bvh8HeaderInitData {
    uint64_t src;
    uint64_t dst;
    uint32_t bvh_offset;
    uint32_t internal_nodes_offset;
    uint32_t primitive_count;
    uint32_t type;
    uint32_t geometry_type;
    uint32_t geometry_count;
    uint32_t leaf_node_offsets_offset;
    uint32_t build_flags;
};
static_assert(sizeof(Bvh8HeaderInitData) == 48u, "radv_header_init_data size");

int32_t to_emulated_float(float f) {
    int32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    return (bits < 0) ? (static_cast<int32_t>(0x80000000u) - bits) : bits;
}

bool run_suite_m4b_bvh8_live(gm::native::NativeComputeRunner &runner,
                             const std::string &bvh8_bundle_path) {
    using namespace gm::native;
    std::string err;
    std::printf("\n=== SUITE 4: M4b BAKED ZERO-SPIR-V BVH8 GMNIRB1 LIVE GPU ===\n");

    Gmnirb1Bundle bundle;
    const auto st = bundle.load_from_file(bvh8_bundle_path, 0ull);
    LIVE_CHECK(st == Gmnirb1Status::Ok, gmnirb1_status_name(st));
    const uint64_t expected_wire_abi = gmnirb1_compute_wire_abi_hash(bundle.mesa_commit());
    LIVE_CHECK(expected_wire_abi != 0ull && bundle.mesa_abi_hash() == expected_wire_abi,
               "BVH8 bundle must match deterministic cross-OS wire ABI hash");
    {
        Gmnirb1Bundle bad_b;
        const auto bst = bad_b.load_from_file(bvh8_bundle_path, expected_wire_abi ^ 1ull);
        LIVE_CHECK(bst == Gmnirb1Status::AbiMismatch, "BVH8 bundle must reject ABI mismatch");
    }

    /* Verify all 20 entries resolve cleanly through the runtime selector */
    for (uint8_t p = 0u; p < static_cast<uint8_t>(NativeRtBvh8Pass::Count); ++p) {
        const Gmnirb1EntryView *v = nullptr;
        LIVE_CHECK(native_rt_bvh8_select_bundle_entry(bundle, static_cast<NativeRtBvh8Pass>(p), &v) ==
                       NativeRtBvh8Status::Ok && v != nullptr,
                   "select BVH8 pass entry");
    }
    std::printf("M4b_BVH8_BUNDLE     : PASS | entries=%zu/20 bundle_abi=0x%016llx wire_abi=0x%016llx commit=%s spirv_magic=0\n",
                bundle.entries().size(),
                static_cast<unsigned long long>(bundle.mesa_abi_hash()),
                static_cast<unsigned long long>(expected_wire_abi),
                bundle.mesa_commit().c_str());

    /* 1. Class A pure-NIR rt_instance_transpose (128 Metal 4x3 -> GFX12 3x4 instances) */
    {
        const Gmnirb1EntryView *v = nullptr;
        LIVE_CHECK(native_rt_bvh8_select_bundle_entry(bundle, NativeRtBvh8Pass::InstanceTranspose, &v) ==
                       NativeRtBvh8Status::Ok,
                   "select rt_instance_transpose");
        NativeCompiledKernel k{};
        LIVE_CHECK(compile_bvh8_entry(runner, v, k, err), err.c_str());

        constexpr uint32_t kInsts = 128u;
        NativeBuffer b_src{}, b_dst{}, b_pc{};
        LIVE_CHECK(runner.alloc_buffer(kInsts * 64u, true, b_src, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(kInsts * 64u, true, b_dst, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u, true, b_pc, err), err.c_str());

        auto *src_f = static_cast<float *>(b_src.cpu);
        auto *src_u = static_cast<uint32_t *>(b_src.cpu);
        for (uint32_t i = 0; i < kInsts; ++i) {
            for (uint32_t col = 0; col < 4u; ++col) {
                for (uint32_t row = 0; row < 3u; ++row)
                    src_f[i * 16u + col * 3u + row] = float(i) * 0.25f + float(col) * 10.0f + float(row) + 1.0f;
            }
            src_u[i * 16u + 12u] = 0xFF000000u | i;
            src_u[i * 16u + 13u] = 0x12340000u ^ i;
            src_u[i * 16u + 14u] = 0xCAFE0000u + i;
            src_u[i * 16u + 15u] = 0x00000001u;
        }
        std::memset(b_dst.cpu, 0, kInsts * 64u);

        struct TransposePc { uint64_t src_va; uint64_t dst_va; uint32_t count; uint32_t pad; };
        TransposePc pc{b_src.gpu_va, b_dst.gpu_va, kInsts, 0u};
        std::memcpy(b_pc.cpu, &pc, sizeof(pc));

        NativeDispatchSpec ds{};
        ds.kernel = &k;
        ds.threads[0] = 64u; ds.threads[1] = 1u; ds.threads[2] = 1u;
        ds.groups[0] = (kInsts + 63u) / 64u; ds.groups[1] = 1u; ds.groups[2] = 1u;
        ds.tier2_heap_va = b_pc.gpu_va; /* Binds push_args_va to s[2:3] */
        auto res = runner.run_dispatches({ds});
        LIVE_CHECK(res.ok && res.used_umq, res.error.c_str());

        const auto *dst_f = static_cast<const float *>(b_dst.cpu);
        const auto *dst_u = static_cast<const uint32_t *>(b_dst.cpu);
        uint32_t mismatches = 0u;
        for (uint32_t i = 0; i < kInsts; ++i) {
            for (uint32_t row = 0; row < 3u; ++row) {
                for (uint32_t col = 0; col < 4u; ++col) {
                    const float exp = src_f[i * 16u + col * 3u + row];
                    if (dst_f[i * 16u + row * 4u + col] != exp)
                        ++mismatches;
                }
            }
            for (uint32_t t = 12u; t < 16u; ++t) {
                if (dst_u[i * 16u + t] != src_u[i * 16u + t])
                    ++mismatches;
            }
        }
        runner.free_buffer(b_src); runner.free_buffer(b_dst); runner.free_buffer(b_pc);
        LIVE_CHECK(mismatches == 0u, "rt_instance_transpose exact");
        std::printf("M4b_RT_INST_TRANSP  : PASS | umq=1 | w%u | instances=%u dwords=%u mismatches=0\n",
                    k.wave_size, kInsts, kInsts * 16u);
        ++g_pass;
    }

    /* 2. Class B Wave64 bvh8_leaf (64 triangles -> IR triangle+quad nodes + AABB bounds + active count) */
    {
        const Gmnirb1EntryView *v = nullptr;
        LIVE_CHECK(native_rt_bvh8_select_bundle_entry(bundle, NativeRtBvh8Pass::Leaf, &v) ==
                       NativeRtBvh8Status::Ok,
                   "select bvh8_leaf");
        NativeCompiledKernel k{};
        LIVE_CHECK(compile_bvh8_entry(runner, v, k, err), err.c_str());
        LIVE_CHECK(k.wave_size == 64u, "bvh8_leaf must be Wave64");

        constexpr uint32_t kTris = 64u;
        NativeBuffer b_verts{}, b_ir{}, b_hdr{}, b_ids{}, b_pc{};
        LIVE_CHECK(runner.alloc_buffer(kTris * 36u, true, b_verts, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(kTris * sizeof(Bvh8IrTriangleNode), true, b_ir, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(256u, true, b_hdr, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(kTris * 4u, true, b_ids, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(256u, true, b_pc, err), err.c_str());

        auto *vf = static_cast<float *>(b_verts.cpu);
        float ref_min[3] = {std::numeric_limits<float>::infinity(),
                            std::numeric_limits<float>::infinity(),
                            std::numeric_limits<float>::infinity()};
        float ref_max[3] = {-std::numeric_limits<float>::infinity(),
                            -std::numeric_limits<float>::infinity(),
                            -std::numeric_limits<float>::infinity()};
        for (uint32_t i = 0; i < kTris; ++i) {
            const float bx = float(int(i) - 32) * 1.5f;
            const float by = float(i % 8u) * 2.0f - 4.0f;
            const float bz = float(i / 8u) * 0.5f - 2.0f;
            const float pts[3][3] = {
                {bx,        by,        bz},
                {bx + 1.0f, by + 0.5f, bz + 0.25f},
                {bx + 0.25f,by + 1.25f,bz + 0.75f},
            };
            for (int c = 0; c < 3; ++c) {
                for (int a = 0; a < 3; ++a) {
                    vf[i * 9u + c * 3u + a] = pts[c][a];
                    ref_min[a] = std::min(ref_min[a], pts[c][a]);
                    ref_max[a] = std::max(ref_max[a], pts[c][a]);
                }
            }
        }
        std::memset(b_ir.cpu, 0, kTris * sizeof(Bvh8IrTriangleNode));
        std::memset(b_ids.cpu, 0xFF, kTris * 4u);

        Bvh8VkIrHeader hdr{};
        const int32_t emu_pos_inf = to_emulated_float(std::numeric_limits<float>::infinity());
        const int32_t emu_neg_inf = to_emulated_float(-std::numeric_limits<float>::infinity());
        for (int a = 0; a < 3; ++a) {
            hdr.min_bounds[a] = emu_pos_inf;
            hdr.max_bounds[a] = emu_neg_inf;
        }
        std::memcpy(b_hdr.cpu, &hdr, sizeof(hdr));

        Bvh8LeafArgs args{};
        args.bvh = b_ir.gpu_va;
        args.header = b_hdr.gpu_va;
        args.ids = b_ids.gpu_va;
        args.geom_data.data = b_verts.gpu_va;
        args.geom_data.indices = 0ull;
        args.geom_data.transform = 0ull;
        args.geom_data.geometry_id = (1u << 31u) | 7u; /* VK_GEOMETRY_OPAQUE | geom 7 */
        args.geom_data.geometry_type = 0u;             /* VK_GEOMETRY_TYPE_TRIANGLES_KHR */
        args.geom_data.first_id = 0u;
        args.geom_data.stride = 12u;
        args.geom_data.vertex_format = 106u;           /* VK_FORMAT_R32G32B32_SFLOAT */
        args.geom_data.index_format = 1000165000u;     /* VK_INDEX_TYPE_NONE_KHR */
        std::memcpy(b_pc.cpu, &args, sizeof(args));

        NativeDispatchSpec ds{};
        ds.kernel = &k;
        ds.threads[0] = 64u; ds.threads[1] = 1u; ds.threads[2] = 1u;
        ds.groups[0] = 1u; ds.groups[1] = 1u; ds.groups[2] = 1u;
        ds.tier2_heap_va = b_pc.gpu_va;
        auto res = runner.run_dispatches({ds});
        LIVE_CHECK(res.ok && res.used_umq, res.error.c_str());

        Bvh8VkIrHeader got_hdr{};
        std::memcpy(&got_hdr, b_hdr.cpu, sizeof(got_hdr));
        const auto *got_nodes = static_cast<const Bvh8IrTriangleNode *>(b_ir.cpu);
        const auto *got_ids = static_cast<const uint32_t *>(b_ids.cpu);

        uint32_t mismatches = 0u;
        if (got_hdr.active_leaf_count != kTris) ++mismatches;
        for (int a = 0; a < 3; ++a) {
            if (got_hdr.min_bounds[a] != to_emulated_float(ref_min[a])) ++mismatches;
            if (got_hdr.max_bounds[a] != to_emulated_float(ref_max[a])) ++mismatches;
        }
        for (uint32_t i = 0; i < kTris; ++i) {
            if (got_ids[i] != (i * sizeof(Bvh8IrTriangleNode))) ++mismatches;
            if (got_nodes[i].triangle_id != i ||
                got_nodes[i].geometry_id_and_flags != args.geom_data.geometry_id) {
                ++mismatches;
            }
            for (int c = 0; c < 3; ++c)
                for (int a = 0; a < 3; ++a)
                    if (got_nodes[i].coords[c][a] != vf[i * 9u + c * 3u + a]) ++mismatches;
        }
        runner.free_buffer(b_verts); runner.free_buffer(b_ir); runner.free_buffer(b_hdr);
        runner.free_buffer(b_ids); runner.free_buffer(b_pc);
        LIVE_CHECK(mismatches == 0u, "bvh8_leaf exact");
        std::printf("M4b_BVH8_LEAF       : PASS | umq=1 | w%u | tris=%u active=%u bounds_exact=1 mismatches=0\n",
                    k.wave_size, kTris, got_hdr.active_leaf_count);
        ++g_pass;
    }

    /* 3. Class B Wave64 bvh8_header (populates NativeRtBvh8AccelHeader from vk_ir_header) */
    {
        const Gmnirb1EntryView *v = nullptr;
        LIVE_CHECK(native_rt_bvh8_select_bundle_entry(bundle, NativeRtBvh8Pass::HeaderInit, &v) ==
                       NativeRtBvh8Status::Ok,
                   "select bvh8_header");
        NativeCompiledKernel k{};
        LIVE_CHECK(compile_bvh8_entry(runner, v, k, err), err.c_str());
        LIVE_CHECK(k.wave_size == 64u, "bvh8_header must be Wave64");

        NativeBuffer b_ir_hdr{}, b_as_hdr{}, b_init{}, b_pc{};
        LIVE_CHECK(runner.alloc_buffer(256u, true, b_ir_hdr, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(256u, true, b_as_hdr, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u * sizeof(Bvh8HeaderInitData), true, b_init, err), err.c_str());
        LIVE_CHECK(runner.alloc_buffer(64u, true, b_pc, err), err.c_str());

        Bvh8VkIrHeader src_hdr{};
        src_hdr.dst_node_offset = 2048u;
        std::memcpy(b_ir_hdr.cpu, &src_hdr, sizeof(src_hdr));
        std::memset(b_as_hdr.cpu, 0, 256u);

        /* Populate all 64 lanes of the Wave64 group safely with identical valid header init data
         * (header.comp indexes args.headers[gl_GlobalInvocationID.x]). */
        Bvh8HeaderInitData hi{};
        hi.src = b_ir_hdr.gpu_va;
        hi.dst = b_as_hdr.gpu_va;
        hi.bvh_offset = 256u;
        hi.internal_nodes_offset = 512u;
        hi.primitive_count = 64u;
        hi.type = 1u;          /* BOTTOM_LEVEL */
        hi.geometry_type = 0u; /* TRIANGLES */
        hi.geometry_count = 1u;
        hi.leaf_node_offsets_offset = 192u;
        hi.build_flags = 0x10u;
        auto *init_arr = static_cast<Bvh8HeaderInitData *>(b_init.cpu);
        for (uint32_t lane = 0; lane < 64u; ++lane)
            init_arr[lane] = hi;

        const uint64_t headers_va = b_init.gpu_va;
        std::memcpy(b_pc.cpu, &headers_va, sizeof(headers_va));

        NativeDispatchSpec ds{};
        ds.kernel = &k;
        ds.threads[0] = 64u; ds.threads[1] = 1u; ds.threads[2] = 1u;
        ds.groups[0] = 1u; ds.groups[1] = 1u; ds.groups[2] = 1u;
        ds.tier2_heap_va = b_pc.gpu_va;
        auto res = runner.run_dispatches({ds});
        LIVE_CHECK(res.ok && res.used_umq, res.error.c_str());

        NativeRtBvh8AccelHeader got{};
        std::memcpy(&got, b_as_hdr.cpu, sizeof(got));
        const uint32_t exp_compacted = hi.bvh_offset + src_hdr.dst_node_offset; /* 2304 */
        const uint32_t exp_update_x = ((src_hdr.dst_node_offset - hi.internal_nodes_offset) / 128u + 1u) * 8u; /* 104 */
        const uint32_t exp_copy_x = (exp_compacted + 16u * 64u - 1u) / (16u * 64u); /* 3 */
        const uint32_t exp_ser = exp_compacted + 128u; /* align(56, 128) = 128 */
        const uint32_t exp_size = exp_ser - 56u;

        runner.free_buffer(b_ir_hdr); runner.free_buffer(b_as_hdr);
        runner.free_buffer(b_init); runner.free_buffer(b_pc);

        LIVE_CHECK(got.compacted_size == exp_compacted, "compacted_size exact");
        LIVE_CHECK(got.serialization_size == exp_ser, "serialization_size exact");
        LIVE_CHECK(got.size == exp_size, "size exact");
        LIVE_CHECK(got.copy_dispatch_size[0] == exp_copy_x && got.copy_dispatch_size[1] == 1u &&
                       got.copy_dispatch_size[2] == 1u,
                   "copy_dispatch_size exact");
        LIVE_CHECK(got.update_dispatch_size[0] == exp_update_x && got.update_dispatch_size[1] == 1u &&
                       got.update_dispatch_size[2] == 1u,
                   "update_dispatch_size exact");
        LIVE_CHECK(got.primitive_count == hi.primitive_count && got.geometry_count == hi.geometry_count &&
                       got.build_flags == hi.build_flags && got.type == hi.type,
                   "header metadata exact");
        std::printf("M4b_BVH8_HEADER     : PASS | umq=1 | w%u | compacted=%llu update_x=%u copy_x=%u exact=PASS\n",
                    k.wave_size, static_cast<unsigned long long>(got.compacted_size),
                    got.update_dispatch_size[0], got.copy_dispatch_size[0]);
        ++g_pass;
    }

    return true;
}

} // namespace

int main(int argc, char **argv) {
    std::string fsr3_bundle;
    std::string bvh8_bundle;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--fsr3-bundle") == 0)
            fsr3_bundle = argv[++i];
        else if (std::strcmp(argv[i], "--bvh8-bundle") == 0)
            bvh8_bundle = argv[++i];
    }
    if (fsr3_bundle.empty() || bvh8_bundle.empty()) {
        std::fprintf(stderr, "Usage: %s --fsr3-bundle <fsr3_gfx12.gmnirb1> --bvh8-bundle <bvh8_gfx12.gmnirb1>\n",
                     argv[0]);
        return 2;
    }

    gm::native::NativeComputeRunner runner;
    std::string err;
    auto t0 = Clock::now();
    if (!runner.init(err)) {
        std::fprintf(stderr, "FATAL: NativeComputeRunner::init failed: %s\n", err.c_str());
        return 1;
    }
    auto t1 = Clock::now();
    std::printf("LIVE_INIT: gpu=\"%s\" init_wall=%.2f ms rss=%.1f MB\n",
                runner.marketing_name().c_str(), ms_since(t0, t1), peak_rss_mb());

    run_suite_m3_wmma_mtl4(runner);
    run_suite_m3_fsr3_live(runner, fsr3_bundle);
    run_suite_m4a_icb_live(runner);
    run_suite_m4b_bvh8_live(runner, bvh8_bundle);

    std::printf("\nLIVE_M3_M4_SUMMARY: pass=%d fail=%d peak_rss=%.1f MB\n",
                g_pass, g_fail, peak_rss_mb());
    runner.shutdown();
    return (g_fail == 0) ? 0 : 1;
}
