/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#include "gm_native_fx_runner.h"

#include <cmath>

namespace gm::native {

namespace {

inline constexpr uint32_t kNativeFxMaxDim = 16384u;

uint32_t div_up(uint32_t n, uint32_t d) {
    return (n + d - 1u) / d;
}

} // namespace

bool native_fx_plan_mlfg_wmma_block(const gm_native_gpu_profile_t &profile,
                                    const NativeMlfgWmmaParams &params,
                                    bool fp8_weights,
                                    NativeFxDispatchPlan &out_plan) {
    out_plan = {};
    if (!profile.is_gfx12 || profile.num_cu == 0u)
        return false;
    if (params.width == 0u || params.height == 0u ||
        params.width > kNativeFxMaxDim || params.height > kNativeFxMaxDim) {
        return false;
    }
    if ((params.layer_flags & ~3u) != 0u)
        return false;
    if (!std::isfinite(params.dequant_scale))
        return false;

    const uint64_t total_pixels = static_cast<uint64_t>(params.width) * static_cast<uint64_t>(params.height);
    const uint64_t groups_x = (total_pixels + 15ull) / 16ull;
    if (groups_x == 0ull || groups_x > 0xFFFFFFFFull)
        return false;

    out_plan.bundle_entry_name = fp8_weights ? "mlfg_wmma_block_fp8" : "mlfg_wmma_block_f16";
    out_plan.threads[0] = 32u;
    out_plan.threads[1] = 1u;
    out_plan.threads[2] = 1u;
    out_plan.groups[0] = static_cast<uint32_t>(groups_x);
    out_plan.groups[1] = 1u;
    out_plan.groups[2] = 1u;
    out_plan.require_wave32 = true;
    out_plan.mlfg_pc = params;
    out_plan.mlfg_pc.num_tiles = static_cast<uint32_t>(groups_x);
    return true;
}

bool native_fx_plan_spatial_denoise(const NativeSpatialDenoiseParams &params,
                                    NativeFxDispatchPlan &out_plan) {
    out_plan = {};
    if (params.width == 0u || params.height == 0u ||
        params.width > kNativeFxMaxDim || params.height > kNativeFxMaxDim) {
        return false;
    }
    if (!std::isfinite(params.luma_sigma) || params.luma_sigma <= 0.0f) {
        return false;
    }
    out_plan.bundle_entry_name = "spatial_denoise";
    out_plan.threads[0] = 8u;
    out_plan.threads[1] = 8u;
    out_plan.threads[2] = 1u;
    out_plan.groups[0] = div_up(params.width, 8u);
    out_plan.groups[1] = div_up(params.height, 8u);
    out_plan.groups[2] = 1u;
    out_plan.require_wave32 = false;
    return true;
}

bool native_fx_plan_temporal_denoise(const NativeTemporalDenoiseParams &params,
                                     NativeFxDispatchPlan &out_plan) {
    out_plan = {};
    if (params.width == 0u || params.height == 0u ||
        params.width > kNativeFxMaxDim || params.height > kNativeFxMaxDim) {
        return false;
    }
    if (!std::isfinite(params.alpha) || params.alpha < 0.0f || params.alpha > 1.0f)
        return false;
    out_plan.bundle_entry_name = "temporal_denoise";
    out_plan.threads[0] = 8u;
    out_plan.threads[1] = 8u;
    out_plan.threads[2] = 1u;
    out_plan.groups[0] = div_up(params.width, 8u);
    out_plan.groups[1] = div_up(params.height, 8u);
    out_plan.groups[2] = 1u;
    out_plan.require_wave32 = false;
    return true;
}

} // namespace gm::native
