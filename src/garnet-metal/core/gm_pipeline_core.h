/*
 * gm_pipeline_core.h - Pipeline core: flat PSO state structs, 256-entry
 * Render PSO LRU, C11 open-addressing compute specialization hash table, device-wide
 * GPL & GRBA cache merge, graphics-only opt-in async PSO, WS pre-warm planner, and
 * native CoreML/MPS/MPSGraph WMMA dispatch hook (FP16/BF16/INT8 default ON, FP32 modes).
 */
#ifndef GARNET_METAL_CORE_GM_PIPELINE_CORE_H
#define GARNET_METAL_CORE_GM_PIPELINE_CORE_H

#include "gm_vk_device.h"
#include "../garnet_render_pso_cache.h"
#include "../garnet_gpl_cache.h"
#include "../garnet_mps_wmma.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Compute Specialization Open-Addressing Hash Table (zero Foundation boxing) ---- */
typedef struct {
    uint32_t local[3];
    uint32_t multi_region_flags;
} gm_comp_spec_key_t;

typedef struct {
    gm_comp_spec_key_t key;
    VkPipeline         pipeline;
    uint32_t           hash;
    uint8_t            occupied;
} gm_comp_spec_slot_t;

typedef struct {
    gm_mutex_t           mu; /* Rank 4 */
    gm_comp_spec_slot_t *slots;
    uint32_t             cap;
    uint32_t             count;
} gm_comp_spec_table_t;

void       gm_comp_spec_init(gm_comp_spec_table_t *t, uint32_t initial_cap);
void       gm_comp_spec_destroy(gm_comp_spec_table_t *t, gm_vk_device_t *vkd);
VkPipeline gm_comp_spec_lookup(gm_comp_spec_table_t *t, const gm_comp_spec_key_t *key);
bool       gm_comp_spec_insert(gm_comp_spec_table_t *t, const gm_comp_spec_key_t *key,
                               VkPipeline pipe);
/* Insert or return existing pipeline on duplicate key (out_existing != VK_NULL_HANDLE means
 * caller's `pipe` was NOT stored and caller must destroy `pipe` to avoid VkPipeline leak). */
VkPipeline gm_comp_spec_insert_or_get(gm_comp_spec_table_t *t, const gm_comp_spec_key_t *key,
                                      VkPipeline pipe, bool *out_inserted);

/* ---- CoreML / MPS / MPSGraph WMMA Classification & Mode Governance ---- */
typedef enum {
    GM_WMMA_OP_NONE       = 0,
    GM_WMMA_OP_GEMM_FP16  = 1, /* f16MatrixMultiply{NN,NT,TN,TT} */
    GM_WMMA_OP_GEMM_F1632 = 2, /* f1632MatrixMultiply* (FP16 in, FP32 acc/out) */
    GM_WMMA_OP_GEMM_BF16  = 3, /* bf16MatrixMultiply* */
    GM_WMMA_OP_GEMM_INT8  = 4, /* i8MatrixMultiply* */
    GM_WMMA_OP_GEMM_FP32  = 5, /* f32MatrixMultiply* (default exact tiled SGEMM, opt-in bf16split/fp16) */
    GM_WMMA_OP_CONV_NHWC_FP16 = 6, /* AMDConvolution::ndArrayConvolution2DAMD_NHWC (FP16) */
    GM_WMMA_OP_CONV_NHWC_FP32 = 7, /* AMDConvolution::ndArrayConvolution2DAMD_NHWC (FP32) */
    GM_WMMA_OP_CONV_NCHW_FP16 = 8, /* ndArrayConvolution2DAMD_NCHW / ndArrayWinogradAMD_NCHW (FP16) */
    GM_WMMA_OP_CONV_NCHW_FP32 = 9, /* ndArrayConvolution2DAMD_NCHW (FP32 BF16-split / fast) */
    GM_WMMA_OP_GEMM_FP8_E4M3  = 10, /* fp8e4m3MatrixMultiply* / MPSGraph FP8 E4M3 GEMM */
    GM_WMMA_OP_GEMM_FP8_E5M2  = 11, /* fp8e5m2MatrixMultiply* / MPSGraph FP8 E5M2 GEMM */
} gm_wmma_op_kind_t;

static inline bool gm_wmma_op_is_gemm(gm_wmma_op_kind_t k) {
    return (k >= GM_WMMA_OP_GEMM_FP16 && k <= GM_WMMA_OP_GEMM_FP32) ||
           k == GM_WMMA_OP_GEMM_FP8_E4M3 || k == GM_WMMA_OP_GEMM_FP8_E5M2;
}

typedef enum {
    GM_FP32_MODE_EXACT     = 0, /* Exact FP32 tiled SGEMM (default) */
    GM_FP32_MODE_BF16SPLIT = 1, /* Opt-in 3-term BF16/Ozaki split (~1e-6) */
    GM_FP32_MODE_FP16      = 2, /* Opt-in FP16 fast (~1e-3) */
} gm_mps_fp32_mode_t;

/* 36-byte Apple MPSMatrixMulParameters wire layout (buffer slot 4). */
typedef struct {
    uint32_t result_rows;
    uint32_t result_cols;
    uint32_t inner_dim;
    uint32_t lda_bytes;
    uint32_t ldb_bytes;
    uint32_t ldc_bytes;
    uint32_t ldd_bytes;
    float    alpha;
    float    beta;
} gm_mps_gemm_params_t;

_Static_assert(sizeof(gm_mps_gemm_params_t) == 36u, "MPSMatrixMulParameters must be 36 bytes");

typedef struct {
    gm_wmma_op_kind_t             op_kind;
    bool                          trans_a;
    bool                          trans_b;
    bool                          aligned;
    bool                          eligible;
    garnet_mps_wmma_kernel_info_t conv_info;
} gm_wmma_kernel_meta_t;

typedef struct {
    bool             enabled;         /* Default ON for FP16/BF16/INT8; GARNET_MPS_WMMA=0 kills */
    bool             is_ws;           /* Permanently OFF in WindowServer (M4EX06) */
    gm_mps_fp32_mode_t fp32_mode;     /* Exact default; GARNET_MPS_FP32_MODE=bf16split|fp16 */
    garnet_mps_wmma_mode_t conv_fp32_mode;
} gm_wmma_policy_t;

typedef struct {
    VkBuffer        bufs[5];
    uint64_t        offsets[5];
    uint64_t        lengths[5];
    uintptr_t       ids[5];
    const void     *params_ptr;
    size_t          params_len;
    uint32_t        grid[3];
    uint32_t        batch;
    uint64_t        batch_stride_a;
    uint64_t        batch_stride_b;
    uint64_t        batch_stride_d;
    bool            d_read_only;
} gm_wmma_dispatch_req_t;

typedef struct {
    uint32_t        grid_x;
    uint32_t        grid_y;
    uint32_t        grid_z;
    uint32_t        m, n, k;
    float           alpha, beta;
    bool            use_bdirect;
    gm_wmma_op_kind_t op_kind;
    gm_mps_fp32_mode_t fp32_mode;
} gm_wmma_dispatch_plan_t;

/* ---- Flat C11 Hot-Path PSO State ---- */
typedef struct {
    _Atomic uintptr_t     vk_pipeline;  /* Supports atomic async placeholder -> real swap */
    VkPipeline            placeholder;
    VkPipelineLayout      layout;
    uint32_t              push_bytes;
    uint32_t              sample_count;
    bool                  uses_gpl;
    bool                  async_pending;
    bool                  is_render_fallback;
} gm_render_pso_fast_t;

typedef struct {
    VkPipeline            base_pipeline;
    VkPipelineLayout      layout;
    uint32_t              push_bytes;
    uint32_t              required_subgroup_size;
    gm_comp_spec_table_t  spec_table;
    gm_wmma_kernel_meta_t wmma;
    bool                  labeled_cached;
} gm_compute_pso_fast_t;

/* ---- Process-Wide Refcounted Compute VkPipeline Variant Cache ---- */
#define GM_COMP_PIPE_CACHE_CAP 512u
#define GM_COMP_PIPE_MAX_SPEC  64u

typedef struct {
    VkDevice dev;
    uint8_t  spv_sha[32];
    uint64_t layout_hash;
    uint64_t pipeline_flags;
    uint32_t stage_flags;
    uint32_t req_subgroup_size;
    uint32_t local[3];
    uint32_t spec_count;
    uint32_t spec_vals[GM_COMP_PIPE_MAX_SPEC];
} gm_comp_pipe_key_t;

typedef struct {
    gm_comp_pipe_key_t key;
    VkPipeline         pipeline;
    gm_vk_device_t    *vkd;
    _Atomic uint32_t   refcnt;
    uint64_t           lru;
    uint32_t           hash;
} gm_comp_pipe_entry_t;

typedef struct {
    gm_comp_pipe_entry_t *slots[GM_COMP_PIPE_CACHE_CAP];
    uint64_t              lru_seq;
    uint32_t              count;
    uint64_t              hits;
    uint64_t              misses;
    uint64_t              evictions;
} gm_comp_pipe_cache_t;

/* ---- Pipeline Cache & Async PSO Manager ---- */
typedef struct {
    gm_vk_device_t          *vkd;
    gm_fast_mutex_t          pso_cache_mu; /* Rank 4 (pure-memory LRU cache) */
    gm_fast_mutex_t          gpl_cache_mu; /* Rank 4 (pure-memory GPL cache) */

    bool                     render_pso_cache_on;
    bool                     comp_pso_cache_on;
    bool                     app_async_pso_on; /* Strictly graphics-only */
    bool                     prewarm_enabled;
    uint32_t                 prewarm_workers;

    garnet_render_pso_cache_t render_lru;
    garnet_gpl_cache_t        gpl_cache;
    gm_comp_pipe_cache_t      comp_pipe_cache;
    gm_wmma_policy_t          wmma_policy;

    /* Telemetry counters. */
    uint64_t                 render_pso_hits;
    uint64_t                 render_pso_misses;
    uint64_t                 async_fast_hits;
    uint64_t                 async_placeholders_installed;
    uint64_t                 wmma_dispatches;
    uint64_t                 wmma_fallbacks;
    uint64_t                 grba_merges;
} gm_pipeline_mgr_t;

void gm_pipeline_mgr_init(gm_pipeline_mgr_t *mgr, gm_vk_device_t *vkd, long ncpu);
void gm_pipeline_mgr_destroy(gm_pipeline_mgr_t *mgr);

/* Process-wide thread-safe compute VkPipeline variant cache (respects GARNET_NO_COMP_PSO_CACHE=1).
 * lookup and insert_or_get return a retained gm_comp_pipe_entry_t* that caller releases via
 * gm_comp_pipe_entry_release(entry, device_alive). */
gm_comp_pipe_entry_t *gm_comp_pipe_cache_lookup(gm_pipeline_mgr_t *mgr,
                                                const gm_comp_pipe_key_t *key);
gm_comp_pipe_entry_t *gm_comp_pipe_cache_insert_or_get(gm_pipeline_mgr_t *mgr,
                                                       const gm_comp_pipe_key_t *key,
                                                       VkPipeline pipe,
                                                       bool *out_inserted);
void gm_comp_pipe_entry_release(gm_comp_pipe_entry_t *entry, bool device_alive);

/* Render PSO 256-entry LRU cache (lookup/insert returns evicted pointer for out-of-lock release). */
GM_HOT void *gm_render_pso_cache_lookup(gm_pipeline_mgr_t *mgr, const garnet_render_pso_key_t *key);
GM_HOT void *gm_render_pso_cache_lookup_retained(gm_pipeline_mgr_t *mgr,
                                                 const garnet_render_pso_key_t *key,
                                                 void (*retain_fn)(void *));
void *gm_render_pso_cache_insert(gm_pipeline_mgr_t *mgr, const garnet_render_pso_key_t *key, void *val);
bool  gm_render_pso_cache_admit(const gm_pipeline_mgr_t *mgr,
                                bool is_render_fallback, bool is_tess, bool is_icb,
                                bool has_vft, bool has_rt);

/* Labeled compute PSO cache admission (excludes reflection/ICB/VFT/RT special cases). */
bool  gm_comp_pso_cache_admit(const gm_pipeline_mgr_t *mgr,
                              bool wants_reflection, bool is_icb, bool has_vft, bool is_rt);

/* Merge validated "GRBA" binary archive VkPipelineCache blob into device pipeline cache. */
VkResult gm_pipeline_merge_grba_cache(gm_pipeline_mgr_t *mgr, const void *blob, size_t len);

/* Graphics-only opt-in async PSO fast probe (FAIL_ON_PIPELINE_COMPILE_REQUIRED).
 * Compute PSOs NEVER enter this path. */
VkResult gm_render_pso_try_fast_or_placeholder(gm_pipeline_mgr_t *mgr,
                                               const VkGraphicsPipelineCreateInfo *ci,
                                               VkPipeline placeholder,
                                               gm_render_pso_fast_t *pso_out,
                                               bool *needs_bg_compile_out);
void     gm_render_pso_publish_async(gm_render_pso_fast_t *pso, VkPipeline real_pipe);

/* WindowServer parallel pre-warm variant planner. */
uint32_t gm_pipeline_ws_prewarm_variants(const gm_pipeline_mgr_t *mgr,
                                         uint32_t *out_color_fmts,
                                         uint32_t *out_depth_fmts,
                                         uint32_t max_variants);

/* CoreML / MPS / MPSGraph WMMA classification & fail-closed dispatch hook. */
gm_wmma_policy_t gm_wmma_parse_policy(bool is_ws, const char *wmma_env, const char *fp32_env);
bool gm_wmma_classify_kernel(const char *fn_name,
                             const rdna4x_v4_bind_plan_t *plan,
                             const uint32_t *spv_words,
                             size_t spv_word_count,
                             gm_wmma_kernel_meta_t *out);

bool gm_wmma_plan_dispatch(const gm_pipeline_mgr_t *mgr,
                           const gm_wmma_kernel_meta_t *kmeta,
                           const gm_wmma_dispatch_req_t *req,
                           gm_wmma_dispatch_plan_t *plan_out);

/* Full dispatch hook invoked from gm_render_compute_encode before standard ABI v4 dispatch.
 * Returns true iff WMMA push-descriptor dispatch was emitted; false -> fail-closed fallback. */
bool gm_wmma_dispatch_hook(gm_pipeline_mgr_t *mgr,
                           const gm_compute_pso_fast_t *pso,
                           const gm_wmma_dispatch_req_t *req,
                           VkCommandBuffer cmd,
                           VkPipeline wmma_pipe,
                           VkPipelineLayout wmma_layout,
                           gm_wmma_dispatch_plan_t *plan_out);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_PIPELINE_CORE_H */
