/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_fx_runner.h - Pure-native garnet-fx / MetalFX (MLFG WMMA, Spatial
 * Denoise, Temporal Denoise, FSR 3.1.6 compute passes) planner over GMNIRB1
 * serialized NIR bundles and GFX12 PM4 (zero Vulkan, zero runtime SPIR-V).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_FX_RUNNER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_FX_RUNNER_H

#include "gm_native_compute_pure.h"
#include "gm_native_nir_bundle.h"

#include <cstdint>
#include <string>

namespace gm::native {

/* Exact 32-byte GPU params block matching GMNIRB1 "mlfg_wmma_block_f16" / "mlfg_wmma_block_fp8".
 * Offsets match gm_meta_build_mlfg_wmma_block_nir:
 *   0: num_tiles, 4: weight_off_el, 8: bias_off_el, 12: layer_flags (bit0=ReLU, bit1=residual),
 *   16: _pad, 20: dequant_scale, 24: width, 28: height. */
struct NativeMlfgWmmaParams {
    uint32_t num_tiles = 0u;      /* populated by planner: ceil(width * height / 16) */
    uint32_t weight_off_el = 0u;
    uint32_t bias_off_el = 0u;
    uint32_t layer_flags = 0u;    /* bit 0 = ReLU, bit 1 = residual add */
    uint32_t _pad = 0u;
    float    dequant_scale = 1.0f;
    uint32_t width = 0u;
    uint32_t height = 0u;
};
static_assert(sizeof(NativeMlfgWmmaParams) == 32u, "NativeMlfgWmmaParams ABI size");

/* Exact 16-byte GPU params block matching GMNIRB1 "spatial_denoise".
 * Offsets match gm_meta_build_spatial_denoise_nir:
 *   0: width, 4: height, 8: flags, 12: luma_sigma. */
struct NativeSpatialDenoiseParams {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t flags = 0u;
    float    luma_sigma = 0.1f;
};
static_assert(sizeof(NativeSpatialDenoiseParams) == 16u, "NativeSpatialDenoiseParams ABI size");

/* Exact 16-byte params block for GMNIRB1 "temporal_denoise". */
struct NativeTemporalDenoiseParams {
    uint32_t width = 0u;
    uint32_t height = 0u;
    float    alpha = 0.1f;
    uint32_t reset = 0u;
};
static_assert(sizeof(NativeTemporalDenoiseParams) == 16u, "NativeTemporalDenoiseParams ABI size");

struct NativeFxDispatchPlan {
    std::string          bundle_entry_name;
    uint32_t             threads[3] = {8u, 8u, 1u};
    uint32_t             groups[3] = {0u, 0u, 0u};
    bool                 require_wave32 = false;
    NativeMlfgWmmaParams mlfg_pc = {}; /* Ready-to-upload 32B PC with num_tiles populated */
};

/* Plan an MLFG Wave32 16x16x16 WMMA refinement block dispatch (fail-closed). */
bool native_fx_plan_mlfg_wmma_block(const gm_native_gpu_profile_t &profile,
                                    const NativeMlfgWmmaParams &params,
                                    bool fp8_weights,
                                    NativeFxDispatchPlan &out_plan);

/* Plan a 5x5 edge-stopping spatial denoiser dispatch (fail-closed). */
bool native_fx_plan_spatial_denoise(const NativeSpatialDenoiseParams &params,
                                    NativeFxDispatchPlan &out_plan);

/* Plan a temporal EMA denoiser dispatch (fail-closed). */
bool native_fx_plan_temporal_denoise(const NativeTemporalDenoiseParams &params,
                                     NativeFxDispatchPlan &out_plan);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_FX_RUNNER_H */
