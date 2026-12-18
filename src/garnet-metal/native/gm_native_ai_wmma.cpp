/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#include "gm_native_ai_wmma.h"

#include <cstring>
#include <limits>

namespace gm::native {

namespace {

bool parse_u16_tag(const char **p, const char *tag, uint16_t min_v, uint16_t max_v, uint16_t &out) {
    const size_t tlen = std::strlen(tag);
    if (std::strncmp(*p, tag, tlen) != 0)
        return false;
    const char *s = *p + tlen;
    if (*s < '0' || *s > '9')
        return false;
    uint32_t v = 0u;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        if (v > max_v)
            return false;
        ++s;
    }
    if (v < min_v)
        return false;
    *p = s;
    out = static_cast<uint16_t>(v);
    return true;
}

uint32_t dtype_input_bytes(NativeWmmaDtype dt) {
    switch (dt) {
    case NativeWmmaDtype::Int8:
    case NativeWmmaDtype::Uint8:
    case NativeWmmaDtype::Fp8E4m3:
    case NativeWmmaDtype::Fp8E5m2:
        return 1u;
    case NativeWmmaDtype::Fp16:
    case NativeWmmaDtype::Bf16:
        return 2u;
    default:
        return 0u;
    }
}

uint32_t dtype_output_bytes(NativeWmmaDtype dt, bool output_fp32) {
    if (output_fp32 || dt == NativeWmmaDtype::Int8 || dt == NativeWmmaDtype::Uint8)
        return 4u;
    return (dt == NativeWmmaDtype::None) ? 0u : 2u;
}

bool mul_u64_checked(uint64_t a, uint64_t b, uint64_t &out) {
    if (a == 0ull || b == 0ull) {
        out = 0ull;
        return true;
    }
    if (a > std::numeric_limits<uint64_t>::max() / b)
        return false;
    out = a * b;
    return true;
}

bool add_u64_checked(uint64_t a, uint64_t b, uint64_t &out) {
    if (a > std::numeric_limits<uint64_t>::max() - b)
        return false;
    out = a + b;
    return true;
}

bool validate_matrix_span(uint64_t va,
                          uint64_t off,
                          uint64_t len,
                          uint32_t elem_bytes,
                          uint64_t batch_cnt,
                          uint64_t batch_stride_el,
                          uint64_t mat_span_el,
                          uint64_t &out_eff_va,
                          uint32_t &out_base_el) {
    if (va == 0ull || elem_bytes == 0u || (off % elem_bytes) != 0ull || off > len)
        return false;
    uint64_t batch_el = 0ull;
    if (batch_cnt > 1ull && !mul_u64_checked(batch_cnt - 1ull, batch_stride_el, batch_el))
        return false;
    uint64_t total_el = 0ull;
    if (!add_u64_checked(batch_el, mat_span_el, total_el))
        return false;
    if (total_el > std::numeric_limits<uint32_t>::max())
        return false;
    uint64_t need_bytes = 0ull;
    if (!mul_u64_checked(total_el, elem_bytes, need_bytes))
        return false;
    if (need_bytes > len - off)
        return false;
    out_eff_va = va + off;
    out_base_el = 0u;
    return true;
}

} // namespace

bool native_ai_wmma_enabled(bool is_windowserver, const char *env_val) {
    if (is_windowserver)
        return false; /* Permanently disabled in WindowServer */
    if (!env_val || !env_val[0])
        return true; /* Default ON */
    if (std::strcmp(env_val, "0") == 0 ||
        std::strcmp(env_val, "off") == 0 ||
        std::strcmp(env_val, "false") == 0 ||
        std::strcmp(env_val, "no") == 0) {
        return false;
    }
    return true;
}

bool native_ai_wmma_profile_supported(const gm_native_gpu_profile_t &profile,
                                      NativeWmmaDtype dtype) {
    /* All RDNA 4 (GFX1200 / GFX1201) SKUs support native Wave32 16x16x16 WMMA
     * across FP16, BF16, INT8, UINT8, FP8 E4M3, and FP8 E5M2. */
    if (!profile.is_gfx12 || profile.num_cu == 0u)
        return false;
    return dtype != NativeWmmaDtype::None;
}

bool native_ai_wmma_match_mlx(const std::string &func_name,
                              const NativeWmmaFcFlags &fc_flags,
                              const NativeAirBufferSlotSummary &slots,
                              NativeWmmaKernelMatch &out_match) {
    out_match = {};
    if (func_name.empty())
        return false;

    /* Reject fused epilogues or broadcast batching (must fall back to AIR->NIR->ACO). */
    if (fc_flags.has_explicit_fcs &&
        (fc_flags.has_batch || fc_flags.use_out_source || fc_flags.do_axpby)) {
        return false;
    }

    /* Exact MLX ABI v4 slot set: [[buffer(0)]] A, [[buffer(1)]] B, [[buffer(3)]] D, [[buffer(4)]] Params. */
    constexpr uint32_t kMlxExpectedSlotMask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    if (slots.buffer_slot_mask != kMlxExpectedSlotMask ||
        slots.texture_count != 0u || slots.sampler_count != 0u) {
        return false;
    }

    static constexpr const char kPrefix[] = "steel_gemm_fused_";
    if (func_name.rfind(kPrefix, 0) != 0)
        return false;

    const char *p = func_name.c_str() + std::strlen(kPrefix);
    bool trans_a = false, trans_b = false;
    if (std::strncmp(p, "nn_", 3) == 0) { trans_a = false; trans_b = false; }
    else if (std::strncmp(p, "nt_", 3) == 0) { trans_a = false; trans_b = true; }
    else if (std::strncmp(p, "tn_", 3) == 0) { trans_a = true; trans_b = false; }
    else if (std::strncmp(p, "tt_", 3) == 0) { trans_a = true; trans_b = true; }
    else return false;
    p += 3;

    NativeWmmaDtype dt = NativeWmmaDtype::None;
    if (std::strncmp(p, "float16_float16_", 16) == 0) {
        dt = NativeWmmaDtype::Fp16;
        p += 16;
    } else if (std::strncmp(p, "bfloat16_bfloat16_", 18) == 0) {
        dt = NativeWmmaDtype::Bf16;
        p += 18;
    } else {
        return false;
    }

    uint16_t bm = 0, bn = 0, bk = 0;
    if (!parse_u16_tag(&p, "bm", 16u, 256u, bm)) return false;
    if (!parse_u16_tag(&p, "_bn", 16u, 256u, bn)) return false;
    if (!parse_u16_tag(&p, "_bk", 8u, 128u, bk)) return false;

    out_match.eligible = true;
    out_match.is_mps = false;
    out_match.dtype = dt;
    out_match.trans_a = trans_a;
    out_match.trans_b = trans_b;
    out_match.bm = bm;
    out_match.bn = bn;
    out_match.bk = bk;
    return true;
}

bool native_ai_wmma_match_mps(const std::string &func_name,
                              const NativeAirBufferSlotSummary &slots,
                              NativeWmmaKernelMatch &out_match) {
    out_match = {};
    if (func_name.empty() || slots.texture_count != 0u || slots.sampler_count != 0u)
        return false;

    const bool is_conv = (func_name.find("mps_conv2d") != std::string::npos ||
                          func_name.find("MPSCNNConvolution") != std::string::npos);
    const bool is_gemm = (func_name.find("mps_gemm") != std::string::npos ||
                          func_name.find("MPSMatrixMultiplication") != std::string::npos);
    if (!is_conv && !is_gemm)
        return false;

    NativeWmmaDtype dt = NativeWmmaDtype::None;
    if (func_name.find("bf16") != std::string::npos || func_name.find("bfloat16") != std::string::npos)
        dt = NativeWmmaDtype::Bf16;
    else if (func_name.find("f16") != std::string::npos || func_name.find("float16") != std::string::npos ||
             func_name.find("half") != std::string::npos)
        dt = NativeWmmaDtype::Fp16;
    else
        return false;

    const bool has_bias = (func_name.find("bias") != std::string::npos);
    const bool apply_relu = (func_name.find("relu") != std::string::npos);
    const uint32_t req_mask = has_bias
                                  ? ((1u << 0u) | (1u << 1u) | (1u << 2u) | (1u << 3u) | (1u << 4u))
                                  : ((1u << 0u) | (1u << 1u) | (1u << 2u) | (1u << 3u));
    if ((slots.buffer_slot_mask & req_mask) != req_mask)
        return false;

    out_match.eligible = true;
    out_match.is_mps = true;
    out_match.dtype = dt;
    out_match.has_bias = has_bias;
    out_match.apply_relu = apply_relu;
    out_match.output_fp32 = (func_name.find("out_f32") != std::string::npos);
    return true;
}

std::string native_ai_wmma_bundle_name(const NativeWmmaKernelMatch &match,
                                       bool aligned_64x64x32,
                                       bool tile_128x128) {
    if (match.is_mps) {
        std::string s = (match.dtype == NativeWmmaDtype::Bf16) ? "mps_conv2d_wmma_bf16"
                                                               : "mps_conv2d_wmma_f16";
        if (match.has_bias && match.apply_relu)
            s += "_bias_relu";
        else if (match.apply_relu)
            s += "_relu";
        else if (match.output_fp32)
            s += "_f32";
        return s;
    }

    const char *dt_str = "f16";
    switch (match.dtype) {
    case NativeWmmaDtype::Fp16: dt_str = "f16"; break;
    case NativeWmmaDtype::Bf16: dt_str = "bf16"; break;
    case NativeWmmaDtype::Int8: dt_str = "i8"; break;
    case NativeWmmaDtype::Uint8: dt_str = "u8"; break;
    case NativeWmmaDtype::Fp8E4m3: dt_str = "fp8_e4m3"; break;
    case NativeWmmaDtype::Fp8E5m2: dt_str = "fp8_e5m2"; break;
    default: return {};
    }
    const char *lay = (!match.trans_a && !match.trans_b)   ? "nn"
                      : (!match.trans_a && match.trans_b)  ? "nt"
                      : (match.trans_a && !match.trans_b)  ? "tn"
                                                           : "tt";
    const char *suffix = (aligned_64x64x32 && tile_128x128 && !match.trans_a)
                             ? "_128x128"
                             : (aligned_64x64x32 ? "_aligned" : "_general");
    return std::string("mlx_gemm_") + dt_str + "_" + lay + suffix;
}

bool native_ai_wmma_plan_dispatch(const NativeWmmaKernelMatch &match,
                                  const gm_native_gpu_profile_t &profile,
                                  const NativeWmmaDispatchInput &in,
                                  NativeWmmaDispatchPlan &out_plan) {
    out_plan = {};
    if (!match.eligible || !native_ai_wmma_profile_supported(profile, match.dtype))
        return false;
    if (in.d_aliases_a_or_b || !in.params_ptr || in.params_len < sizeof(NativeMlxGemmParams))
        return false;

    NativeMlxGemmParams gp = {};
    std::memcpy(&gp, in.params_ptr, sizeof(gp));
    if (gp.m <= 0 || gp.n <= 0 || gp.k <= 0 || gp.lda <= 0 || gp.ldb <= 0 || gp.ldd <= 0)
        return false;
    if (gp.batch_stride_a < 0 || gp.batch_stride_b < 0 || gp.batch_stride_d < 0)
        return false;
    if (gp.batch_ndim > 1)
        return false;

    const uint32_t m = static_cast<uint32_t>(gp.m);
    const uint32_t n = static_cast<uint32_t>(gp.n);
    const uint32_t k = static_cast<uint32_t>(gp.k);
    const uint32_t lda = static_cast<uint32_t>(gp.lda);
    const uint32_t ldb = static_cast<uint32_t>(gp.ldb);
    const uint32_t ldd = static_cast<uint32_t>(gp.ldd);
    const uint32_t batch_cnt = (in.orig_grid_z == 0u) ? 1u : in.orig_grid_z;

    const uint64_t a_rows = match.trans_a ? k : m;
    const uint64_t a_cols = match.trans_a ? m : k;
    const uint64_t b_rows = match.trans_b ? n : k;
    const uint64_t b_cols = match.trans_b ? k : n;
    if (lda < a_cols || ldb < b_cols || ldd < n)
        return false;

    const uint32_t in_eb = dtype_input_bytes(match.dtype);
    const uint32_t out_eb = dtype_output_bytes(match.dtype, match.output_fp32);
    if (in_eb == 0u || out_eb == 0u)
        return false;

    uint64_t a_span = 0u, b_span = 0u, d_span = 0u;
    if (!mul_u64_checked(a_rows - 1ull, lda, a_span) || !add_u64_checked(a_span, a_cols, a_span))
        return false;
    if (!mul_u64_checked(b_rows - 1ull, ldb, b_span) || !add_u64_checked(b_span, b_cols, b_span))
        return false;
    if (!mul_u64_checked(static_cast<uint64_t>(m) - 1ull, ldd, d_span) ||
        !add_u64_checked(d_span, n, d_span))
        return false;

    if (!validate_matrix_span(in.a_va, in.a_off, in.a_len, in_eb, batch_cnt,
                              static_cast<uint64_t>(gp.batch_stride_a), a_span,
                              out_plan.a_effective_va, out_plan.push.a_base_el)) {
        return false;
    }
    if (!validate_matrix_span(in.b_va, in.b_off, in.b_len, in_eb, batch_cnt,
                              static_cast<uint64_t>(gp.batch_stride_b), b_span,
                              out_plan.b_effective_va, out_plan.push.b_base_el)) {
        return false;
    }
    if (!validate_matrix_span(in.d_va, in.d_off, in.d_len, out_eb, batch_cnt,
                              static_cast<uint64_t>(gp.batch_stride_d), d_span,
                              out_plan.d_effective_va, out_plan.push.d_base_el)) {
        return false;
    }
    if (match.has_bias) {
        if (in.bias_va == 0ull || in.bias_len < static_cast<uint64_t>(n) * 4ull)
            return false;
        out_plan.bias_effective_va = in.bias_va;
    }

    const bool aligned = !match.is_mps && !match.trans_a &&
                         ((m & 63u) == 0u) && ((n & 63u) == 0u) && ((k & 31u) == 0u) &&
                         ((lda * in_eb) & 15u) == 0u && ((ldb * in_eb) & 15u) == 0u &&
                         ((out_plan.a_effective_va & 15ull) == 0ull) &&
                         ((out_plan.b_effective_va & 15ull) == 0ull);

    const uint32_t bk_128 = (in_eb == 1u) ? 64u : 32u;
    const bool use_128x128 = aligned && m >= 128u && n >= 128u &&
                             ((m & 127u) == 0u) && ((n & 127u) == 0u) &&
                             ((k & (bk_128 - 1u)) == 0u) &&
                             ((ldd * out_eb) & 15u) == 0u &&
                             ((out_plan.d_effective_va & 15ull) == 0ull);

    out_plan.aligned_64x64x32 = aligned;
    out_plan.tile_128x128 = use_128x128;
    out_plan.bundle_entry_name = native_ai_wmma_bundle_name(match, aligned, use_128x128);
    if (out_plan.bundle_entry_name.empty())
        return false;

    const uint32_t tile_dim = use_128x128 ? 128u : 64u;
    out_plan.push.m = m;
    out_plan.push.n = n;
    out_plan.push.k = k;
    out_plan.push.lda = lda;
    out_plan.push.ldb = ldb;
    out_plan.push.ldd = ldd;
    out_plan.push.batch_stride_a = static_cast<uint32_t>(gp.batch_stride_a);
    out_plan.push.batch_stride_b = static_cast<uint32_t>(gp.batch_stride_b);
    out_plan.push.batch_stride_d = static_cast<uint32_t>(gp.batch_stride_d);
    out_plan.push.tiles_m = (m + tile_dim - 1u) / tile_dim;
    out_plan.push.tiles_n = (n + tile_dim - 1u) / tile_dim;
    out_plan.groups[0] = out_plan.push.tiles_n;
    out_plan.groups[1] = out_plan.push.tiles_m;
    out_plan.groups[2] = batch_cnt;
    out_plan.threads[0] = use_128x128 ? 256u : 128u;
    out_plan.threads[1] = 1u;
    out_plan.threads[2] = 1u;
    return true;
}

} // namespace gm::native
