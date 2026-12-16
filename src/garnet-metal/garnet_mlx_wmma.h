/*
 * garnet_mlx_wmma.h - Objective-C runtime bridge for MLX Metal 3 dense FP16/BF16
 * GEMM (`steel_gemm_fused_*`) native GFX12 WMMA fast path.
 */
#ifndef GARNET_MLX_WMMA_H
#define GARNET_MLX_WMMA_H

#include "core/gm_mlx_wmma.h"

#ifdef __OBJC__
#import "garnet_commands_internal.h"

GARNET_INTERNAL BOOL gm_try_mlx_gemm_wmma(
    const gm_mlx_wmma_kernel_info_t *kinfo,
    const RDNA4StageState *st,
    VkCommandBuffer cmd,
    const uint32_t grid[3],
    BOOL exact);
#endif

#endif /* GARNET_MLX_WMMA_H */
