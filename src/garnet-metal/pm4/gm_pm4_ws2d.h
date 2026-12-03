/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_ws2d.h - WindowServer Dedicated Native 2D Composite PM4 Fast-Path.
 *
 * Strict per-pass eligibility classifier (auto-falling back to RADV for
 * Gaussian blur, CoreImage/QuartzCore custom filters, 3D perspective,
 * unsupported blends/formats, MSAA/MRT, or depth/stencil), lightweight
 * GFX1200/GFX1201 KGQ 2D & compute-composite PM4 builder, and SDMA / DCN
 * direct scanout (RDNA4N_SEL_SCAN_PRESENT) metadata planner.
 */
#ifndef GARNET_METAL_PM4_GM_PM4_WS2D_H
#define GARNET_METAL_PM4_GM_PM4_WS2D_H

#include "gm_pm4_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_PM4_WS2D_MAX_LAYERS 64u

/* Metal MTLPixelFormat numeric values supported by GFX12 WS 2D fast-path. */
#define GM_MTL_FMT_RGBA8_UNORM      70u
#define GM_MTL_FMT_RGBA8_SRGB       71u
#define GM_MTL_FMT_BGRA8_UNORM      80u
#define GM_MTL_FMT_BGRA8_SRGB       81u
#define GM_MTL_FMT_RGB10A2_UNORM    90u
#define GM_MTL_FMT_RGBA16_FLOAT     115u

typedef enum {
    GM_PM4_WS2D_MODE_GFX_KGQ    = 0, /* Lightweight GFX12 KGQ CB/PA_SC/VGT + VS/PS */
    GM_PM4_WS2D_MODE_COMPUTE_2D = 1  /* Compute-to-render-target 2D composite */
} gm_pm4_ws2d_mode_t;

typedef enum {
    GM_PM4_WS2D_OP_SOLID_FILL   = 0,
    GM_PM4_WS2D_OP_LAYER_BLIT   = 1,
    GM_PM4_WS2D_OP_ROUNDED_RECT = 2,
    GM_PM4_WS2D_OP_CUSTOM_MESH  = 3  /* Always falls back to RADV */
} gm_pm4_ws2d_op_t;

typedef enum {
    GM_PM4_WS2D_BLEND_OPAQUE          = 0,
    GM_PM4_WS2D_BLEND_PREMUL_SRC_OVER = 1,
    GM_PM4_WS2D_BLEND_SRC_OVER        = 2,
    GM_PM4_WS2D_BLEND_MULTIPLY        = 3, /* Unsupported -> RADV fallback */
    GM_PM4_WS2D_BLEND_SCREEN          = 4, /* Unsupported -> RADV fallback */
    GM_PM4_WS2D_BLEND_CUSTOM          = 5  /* Unsupported -> RADV fallback */
} gm_pm4_ws2d_blend_t;

typedef enum {
    GM_PM4_WS2D_FILTER_NONE          = 0,
    GM_PM4_WS2D_FILTER_GAUSSIAN_BLUR = 1, /* Unsupported -> RADV fallback */
    GM_PM4_WS2D_FILTER_COREIMAGE     = 2, /* Unsupported -> RADV fallback */
    GM_PM4_WS2D_FILTER_CUSTOM_QC     = 3  /* Unsupported -> RADV fallback */
} gm_pm4_ws2d_filter_t;

typedef struct {
    uint32_t x0;
    uint32_t y0;
    uint32_t x1;
    uint32_t y1;
} gm_pm4_ws2d_rect_t;

/* 2D affine transform (row-major 2x3) + optional perspective row for rejection. */
typedef struct {
    float a, b, tx;
    float c, d, ty;
    float px, py, pw; /* Must be (0, 0, 1) for pure 2D affine */
} gm_pm4_ws2d_matrix_t;

typedef struct {
    gm_pm4_ws2d_op_t     op;
    gm_pm4_ws2d_blend_t  blend;
    gm_pm4_ws2d_filter_t filter;
    uint32_t             src_mtl_format; /* 0 for SOLID_FILL */
    uint64_t             src_gpu_va;     /* 0 for SOLID_FILL */
    uint32_t             src_width;
    uint32_t             src_height;
    uint32_t             src_pitch_bytes;
    uint64_t             layer_desc_va;  /* BDA pointer to GPU-readable layer params */
    gm_pm4_ws2d_rect_t   clip_rect;
    gm_pm4_ws2d_matrix_t transform;
    float                corner_radius;  /* > 0 for rounded-rect mask */
    float                opacity;        /* [0.0, 1.0] */
    bool                 has_3d_perspective;
} gm_pm4_ws2d_layer_t;

typedef struct {
    uint32_t                     gc_version;
    gm_pm4_ws2d_mode_t           mode;
    uint32_t                     dst_mtl_format;
    uint32_t                     dst_bo_handle;
    uint64_t                     dst_gpu_va;
    uint64_t                     dst_bo_offset;
    uint32_t                     dst_width;
    uint32_t                     dst_height;
    uint32_t                     dst_pitch_bytes;
    uint32_t                     dst_swizzle_mode; /* 0 = linear, 1..4 = GFX12 2D swizzle */
    uint32_t                     color_target_count;
    uint32_t                     sample_count;
    bool                         has_depth_stencil;
    const gm_pm4_ws2d_layer_t   *layers;
    uint32_t                     layer_count;
    const gm_pm4_shader_entry_t *vs_shader;      /* Required for MODE_GFX_KGQ */
    const gm_pm4_shader_entry_t *ps_shader;      /* Required for MODE_GFX_KGQ */
    const gm_pm4_shader_entry_t *compute_shader; /* Required for MODE_COMPUTE_2D */
    const char                  *env_override;   /* NULL => getenv("GARNET_NATIVE_PM4") */
    const char                  *ws_env_override;/* NULL => getenv("GARNET_NATIVE_PM4_WS") (default OFF) */
} gm_pm4_ws2d_pass_desc_t;

/* Integrated SDMA copy & DCN direct scanout (RDNA4N_SEL_SCAN_PRESENT) metadata. */
typedef struct {
    bool                 use_sdma_direct_copy; /* Single full-frame opaque identity blit */
    bool                 need_sdma_gcr_rinse;
    uint32_t             sdma_gcr_cntl;        /* 0xC3A1 when rinse required */
    bool                 scanout_eligible;     /* Eligible for RDNA4N_SEL_SCAN_PRESENT */
    struct rdna4n_scan_reg scan_reg;           /* Populated when scanout_eligible */
} gm_pm4_ws2d_present_meta_t;

typedef struct {
    uint32_t len_dw;
    uint32_t draws_emitted;
    uint32_t blend_elisions;
    uint32_t scissor_elisions;
    uint32_t hw_ip_type; /* RDNA4N_HW_IP_GFX or RDNA4N_HW_IP_COMPUTE */
    bool     emitted_clear_state;
    bool     emitted_hiz_l2_tlb_flush;
    bool     needs_radv_full_state_reemit; /* Barrier flag for subsequent RADV KGQ submits */
    gm_pm4_ws2d_present_meta_t present;
} gm_pm4_ws2d_build_result_t;

typedef struct {
    struct rdna4n_cs_in hdr;
    struct rdna4n_cs_ib ib;
} gm_pm4_ws2d_submit_frame_t;

/* Helper to construct an identity 2D affine matrix. */
static inline gm_pm4_ws2d_matrix_t gm_pm4_ws2d_identity_matrix(void) {
    gm_pm4_ws2d_matrix_t m = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f
    };
    return m;
}

/*
 * Experimental opt-in gate for WindowServer 2D PM4 (default OFF behind RADV
 * dynamic_rendering + shader_object + descriptor_buffer).
 * Requires GARNET_NATIVE_PM4 != 0 AND explicit GARNET_NATIVE_PM4_WS=1.
 */
bool gm_pm4_ws2d_runtime_enabled(const char *global_env_override,
                                 const char *ws_env_override,
                                 gm_pm4_fallback_reason_t *out_reason);

/* Verifies exact Navi 44 (GFX1200) & Navi 48 (GFX1201) register offsets at runtime. */
bool gm_pm4_ws2d_verify_hw_regs(uint32_t gc_version);

/* Format support check & GFX12 CB_COLOR0_INFO encoding helper. */
bool gm_pm4_ws2d_format_supported(uint32_t mtl_format);
bool gm_pm4_ws2d_encode_cb_info(uint32_t mtl_format, bool linear, uint32_t *out_cb_info);

/* Strict per-pass eligibility classifier; returns GM_PM4_FALLBACK_RADV with reason on reject. */
gm_pm4_status_t gm_pm4_ws2d_can_handle(const gm_pm4_ws2d_pass_desc_t *pass,
                                       gm_pm4_fallback_reason_t *out_reason);

/* Evaluates SDMA direct copy & DCN direct scanout (SCAN_PRESENT) metadata for a pass. */
gm_pm4_status_t gm_pm4_ws2d_plan_present(const gm_pm4_ws2d_pass_desc_t *pass,
                                         gm_pm4_ws2d_present_meta_t *out_meta);

/*
 * Builds the complete GFX12 PM4 IB for an admitted WindowServer 2D composite pass.
 * Calls gm_pm4_ws2d_can_handle() first; if ineligible, returns GM_PM4_FALLBACK_RADV
 * and writes zero dwords.
 */
gm_pm4_status_t gm_pm4_ws2d_build_pass(const gm_pm4_ws2d_pass_desc_t *pass,
                                       uint32_t *out_ib,
                                       uint32_t cap_dw,
                                       bool emit_fence,
                                       uint64_t fence_gpu_va,
                                       uint64_t timeline_value,
                                       bool fence_interrupt,
                                       gm_pm4_fallback_reason_t *out_reason,
                                       gm_pm4_ws2d_build_result_t *out_result);

/* Frames RDNA4N_SEL_SUBMIT payload for a built WS2D IB. */
gm_pm4_status_t gm_pm4_ws2d_frame_submit(const gm_pm4_ws2d_build_result_t *built,
                                         uint32_t ctx_id,
                                         uint64_t ib_gpu_va,
                                         bool has_fence,
                                         uint32_t fence_handle,
                                         uint32_t fence_offset,
                                         gm_pm4_ws2d_submit_frame_t *out_frame);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_PM4_GM_PM4_WS2D_H */
