/*
 * gm_mlx_wmma.h - Fail-closed recognizer, policy, and dispatch planner for MLX
 * Metal 3 dense FP16/BF16 GEMM (`steel_gemm_fused_{nn,nt,tn,tt}_{float16,bfloat16}_*`)
 * routed to native RDNA 4 (GFX12) Wave32 16x16x16 cooperative-matrix WMMA.
 *
 * Fail-closed contract:
 *  - Default ON outside WindowServer; kill-switch `GARNET_MLX_WMMA=0`.
 *  - Permanently disabled in WindowServer (M4EX06).
 *  - Strictly intercepts homogeneous FP16/BF16 `steel_gemm_fused_{nn,nt,tn,tt}`
 *    kernels with exact ABI v4 slot set `{0, 1, 3, 4}` (rejects fused epilogues
 *    `use_out_source` / `do_axpby`, broadcast `has_batch`, FP32, and `qmm_*`).
 *  - On ANY mismatch, missing hardware capability, aliasing, or bounds violation,
 *    returns false so GarnetMetal falls back to the translated compute PSO.
 */
#ifndef GARNET_METAL_CORE_GM_MLX_WMMA_H
#define GARNET_METAL_CORE_GM_MLX_WMMA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../garnet_devcaps.h"
#include "../garnet_xlate_v4_bind.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GM_MLX_WMMA_DTYPE_NONE = 0,
    GM_MLX_WMMA_DTYPE_FP16 = 1,
    GM_MLX_WMMA_DTYPE_BF16 = 2,
} gm_mlx_wmma_dtype_t;

/* Optional explicit function-constant summary extracted at PSO specialization time. */
typedef struct {
    bool has_explicit_fcs;
    bool has_batch;       /* function_constant(10) */
    bool use_out_source;  /* function_constant(100) */
    bool do_axpby;        /* function_constant(110) */
} gm_mlx_wmma_fc_flags_t;

/* Verified MLX Metal 3 `steel_gemm_fused` kernel classification stored on the PSO. */
typedef struct {
    uint8_t  eligible;   /* 1 iff all name, FC, and ABI v4 bind-plan proofs passed */
    uint8_t  dtype;      /* gm_mlx_wmma_dtype_t (FP16 or BF16) */
    uint8_t  trans_a;    /* 0 = N (A[M,K]), 1 = T (A[K,M]) */
    uint8_t  trans_b;    /* 0 = N (B[K,N]), 1 = T (B[N,K]) */
    uint16_t bm;         /* MLX tile M (e.g. 64) */
    uint16_t bn;         /* MLX tile N (e.g. 64) */
    uint16_t bk;         /* MLX tile K (e.g. 16 or 32) */
    uint8_t  wm;         /* MLX warp tile M (e.g. 2) */
    uint8_t  wn;         /* MLX warp tile N (e.g. 2) */
} gm_mlx_wmma_kernel_info_t;

/* Exact MLX `mlx::steel::GEMMParams` layout bound at Metal `[[buffer(4)]]`. */
typedef struct {
    int32_t M;
    int32_t N;
    int32_t K;
    int32_t lda;
    int32_t ldb;
    int32_t ldd;
    int32_t tiles_n;
    int32_t tiles_m;
    int64_t batch_stride_a;
    int64_t batch_stride_b;
    int64_t batch_stride_d;
    int32_t swizzle_log;
    int32_t gemm_k_iterations_aligned;
    int32_t batch_ndim;
    int32_t _pad_tail;
} gm_mlx_gemm_params_t;

_Static_assert(sizeof(gm_mlx_gemm_params_t) == 72u, "MLX GEMMParams must be 72 bytes");
_Static_assert(offsetof(gm_mlx_gemm_params_t, lda) == 12u, "GEMMParams::lda offset");
_Static_assert(offsetof(gm_mlx_gemm_params_t, batch_stride_a) == 32u, "GEMMParams::batch_stride_a offset");
_Static_assert(offsetof(gm_mlx_gemm_params_t, swizzle_log) == 56u, "GEMMParams::swizzle_log offset");
_Static_assert(offsetof(gm_mlx_gemm_params_t, batch_ndim) == 64u, "GEMMParams::batch_ndim offset");

/* 64-byte push constant block matching `mlx-wmma/mlx_gemm_wmma.comp`. */
typedef struct {
    uint32_t m;
    uint32_t n;
    uint32_t k;
    uint32_t lda;
    uint32_t ldb;
    uint32_t ldd;
    uint32_t a_base_el;
    uint32_t b_base_el;
    uint32_t d_base_el;
    uint32_t batch_stride_a;
    uint32_t batch_stride_b;
    uint32_t batch_stride_d;
    uint32_t tiles_m;
    uint32_t tiles_n;
    uint32_t _pad0;
    uint32_t _pad1;
} gm_mlx_wmma_push_t;

_Static_assert(sizeof(gm_mlx_wmma_push_t) == 64u, "MLX WMMA push constants must be 64 bytes");

/* Dispatch-time inputs passed by the compute encoder for fail-closed validation. */
typedef struct {
    const uint8_t *params_ptr;
    size_t         params_len;
    uint32_t       orig_grid_x;
    uint32_t       orig_grid_y;
    uint32_t       orig_grid_z;
    uint64_t       a_off, a_len;
    uint64_t       b_off, b_len;
    uint64_t       d_off, d_len;
    uintptr_t      a_id, b_id, d_id;
    uint32_t       min_ssbo_align; /* Vulkan minStorageBufferOffsetAlignment (>= 4, power of 2) */
    bool           d_read_only;
} gm_mlx_wmma_dispatch_in_t;

/* Validated dispatch plan output for Vulkan recording. */
typedef struct {
    gm_mlx_wmma_push_t pc;
    uint32_t           grid_x;
    uint32_t           grid_y;
    uint32_t           grid_z;
    uint32_t           spec_trans_a;
    uint32_t           spec_trans_b;
    uint32_t           spec_aligned;
    uint64_t           a_desc_off;
    uint64_t           b_desc_off;
    uint64_t           d_desc_off;
} gm_mlx_wmma_dispatch_out_t;

/* Default ON outside WindowServer; `GARNET_MLX_WMMA=0` disables; always OFF in WindowServer. */
bool gm_mlx_wmma_parse_enabled(bool is_ws, const char *env_val);

/* Check hardware cooperative-matrix & 16-bit storage capabilities for `dtype`. */
bool gm_mlx_wmma_device_caps_ok(
    const rdna4dc_matrix_caps *mcaps,
    gm_mlx_wmma_dtype_t dtype,
    bool subgroup_size_control,
    bool compute_full_subgroups,
    uint32_t min_subgroup_size,
    uint32_t max_subgroup_size,
    bool shader_float16,
    bool shader_bfloat16,
    bool storage_buffer_16bit,
    uint32_t max_workgroup_invocations);

/* Classify a specialized Metal compute kernel against the verified MLX `steel_gemm_fused` ABI. */
bool gm_mlx_wmma_classify_kernel(
    const char *fn_name,
    const rdna4x_v4_bind_plan_t *plan,
    const gm_mlx_wmma_fc_flags_t *fc_flags,
    gm_mlx_wmma_kernel_info_t *out);

/* Fail-closed runtime parameter, grid, aliasing, and bounds validation. */
bool gm_mlx_wmma_prepare_dispatch(
    const gm_mlx_wmma_kernel_info_t *kinfo,
    const gm_mlx_wmma_dispatch_in_t *in,
    gm_mlx_wmma_dispatch_out_t *out);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_MLX_WMMA_H */
