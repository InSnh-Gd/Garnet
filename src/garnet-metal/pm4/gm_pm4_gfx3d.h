/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_gfx3d.h - Tier-3 Common 3D (VS+FS) Direct GFX12 PM4 Fast-Path IB Builder.
 *
 * Consumes RADV-exported GFX12 pipeline templates (radv_darwin_gfx3d_pso_v1) and
 * surface descriptors (radv_darwin_surface_desc_v1), enforces fail-closed pass and
 * draw eligibility, performs dirty-state elision across draws, and emits full
 * CB/DB/GL2 handoff barriers for mid-CB PM4 <-> RADV transitions.
 */
#ifndef GARNET_METAL_PM4_GM_PM4_GFX3D_H
#define GARNET_METAL_PM4_GM_PM4_GFX3D_H

#include "gm_pm4_compute.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef RADV_DARWIN_GFX3D_PM4_ABI_V1

/* ---- Mirror of Mesa radv_darwin_pm4.h Graphics VS+FS PSO & Surface ABI (v1) ---- */
#define RADV_DARWIN_GFX3D_PM4_ABI_V1         1u
#define RADV_DARWIN_SURFACE_PM4_ABI_V1       1u
#define RADV_DARWIN_GFX3D_MAX_RTS            4u
#define RADV_DARWIN_GFX3D_MAX_PS_INPUTS      32u
#define RADV_DARWIN_GFX3D_MAX_USER_SGPRS     32u

#define RADV_DARWIN_GFX3D_F_VS_WAVE32                (1u << 0)
#define RADV_DARWIN_GFX3D_F_PS_WAVE32                (1u << 1)
#define RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE       (1u << 2)
#define RADV_DARWIN_GFX3D_F_USES_DRAW_ID             (1u << 3)
#define RADV_DARWIN_GFX3D_F_HAS_VERTEX_BUFFERS       (1u << 4)
#define RADV_DARWIN_GFX3D_F_NGG_PASSTHRU             (1u << 5)
#define RADV_DARWIN_GFX3D_F_USES_INDIRECT_DESC_VS    (1u << 6)
#define RADV_DARWIN_GFX3D_F_USES_INDIRECT_DESC_PS    (1u << 7)
#define RADV_DARWIN_GFX3D_F_PS_CAN_DISCARD           (1u << 8)
#define RADV_DARWIN_GFX3D_F_PS_EARLY_Z               (1u << 9)
#define RADV_DARWIN_GFX3D_F_PS_WRITES_Z              (1u << 10)
#define RADV_DARWIN_GFX3D_F_PS_WRITES_STENCIL        (1u << 11)
#define RADV_DARWIN_GFX3D_F_PS_WRITES_MEMORY         (1u << 12)
#define RADV_DARWIN_GFX3D_F_RASTER_DISCARD           (1u << 13)
#define RADV_DARWIN_GFX3D_F_HAS_RBPLUS               (1u << 14)
#define RADV_DARWIN_GFX3D_F_DUAL_SRC_BLEND           (1u << 15)
#define RADV_DARWIN_GFX3D_F_LOGIC_OP                 (1u << 16)
#define RADV_DARWIN_GFX3D_F_ALPHA_TO_COVERAGE        (1u << 17)

#define RADV_DARWIN_SURFACE_NONE             0u
#define RADV_DARWIN_SURFACE_COLOR            1u
#define RADV_DARWIN_SURFACE_DEPTH_STENCIL    2u

#define RADV_DARWIN_SURF_F_HAS_DCC           (1u << 0)
#define RADV_DARWIN_SURF_F_HAS_HIZ           (1u << 1)
#define RADV_DARWIN_SURF_F_HAS_DEPTH         (1u << 2)
#define RADV_DARWIN_SURF_F_HAS_STENCIL       (1u << 3)
#define RADV_DARWIN_SURF_F_LINEAR            (1u << 4)
#define RADV_DARWIN_SURF_F_HIZ_WA_PARTIAL    (1u << 5)

typedef struct radv_darwin_gfx3d_stage_sgprs_v1 {
    uint32_t descriptor_sets_enabled;
    uint32_t reserved0;
    radv_darwin_user_sgpr_loc_v1 descriptor_sets[RADV_DARWIN_COMPUTE_MAX_SETS];
    radv_darwin_user_sgpr_loc_v1 indirect_descriptors;
    radv_darwin_user_sgpr_loc_v1 push_constants;
    radv_darwin_user_sgpr_loc_v1 inline_push_constants;
    radv_darwin_user_sgpr_loc_v1 dynamic_descriptors;
    radv_darwin_user_sgpr_loc_v1 dynamic_descriptors_offset_addr;
    radv_darwin_user_sgpr_loc_v1 vs_vertex_buffers;
    radv_darwin_user_sgpr_loc_v1 vs_base_vertex_start_instance;
    radv_darwin_user_sgpr_loc_v1 ngg_lds_layout;
    radv_darwin_user_sgpr_loc_v1 ngg_state;
    radv_darwin_user_sgpr_loc_v1 ps_state;
    radv_darwin_user_sgpr_loc_v1 view_index;
    radv_darwin_user_sgpr_loc_v1 reserved_loc;
} radv_darwin_gfx3d_stage_sgprs_v1;
GM_PM4_STATIC_ASSERT(sizeof(radv_darwin_gfx3d_stage_sgprs_v1) == 96u,
                     "radv_darwin_gfx3d_stage_sgprs_v1 must be 96 B");

typedef struct radv_darwin_gfx3d_pso_v1 {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t gc_version;
    uint32_t address32_hi;
    uint64_t pipeline_hash;
    uint32_t flags;
    uint32_t color_target_count;

    uint64_t vs_code_va;
    uint32_t vs_code_size;
    uint32_t vs_exec_size;
    uint32_t vs_rsrc1;
    uint32_t vs_rsrc2;
    uint32_t vs_rsrc4;
    uint32_t vs_num_user_sgprs;
    uint32_t vs_push_constant_size;
    uint32_t vs_ngg_lds_layout_val;
    uint64_t vs_inline_push_constant_mask;

    uint64_t ps_code_va;
    uint32_t ps_code_size;
    uint32_t ps_exec_size;
    uint32_t ps_rsrc1;
    uint32_t ps_rsrc2;
    uint32_t ps_rsrc4;
    uint32_t ps_num_user_sgprs;
    uint32_t ps_push_constant_size;
    uint32_t ps_num_inputs;
    uint64_t ps_inline_push_constant_mask;

    uint32_t spi_shader_gs_out_config_ps;
    uint32_t pa_cl_vs_out_cntl;
    uint32_t vgt_gs_instance_cnt;
    uint32_t spi_shader_idx_format;
    uint32_t spi_shader_pos_format;
    uint32_t ge_max_output_per_subgroup;
    uint32_t ge_ngg_subgrp_cntl;
    uint32_t ge_cntl;
    uint32_t vgt_primitiveid_en;
    uint32_t vgt_shader_stages_en;
    uint32_t vgt_draw_payload_cntl;
    uint32_t spi_ps_in_control;
    uint32_t spi_shader_z_format;
    uint32_t spi_shader_col_format;
    uint32_t spi_baryc_cntl;
    uint32_t spi_ps_input_ena;
    uint32_t spi_ps_input_addr;
    uint32_t db_shader_control;
    uint32_t pa_sc_hisz_control;
    uint32_t cb_target_mask;
    uint32_t cb_shader_mask;
    uint32_t cb_color_control;
    uint32_t db_depth_control;
    uint32_t db_stencil_control;
    uint32_t pa_cl_clip_cntl;
    uint32_t pa_su_sc_mode_cntl;
    uint32_t pa_sc_mode_cntl_1_no_hiz;
    uint32_t pa_sc_mode_cntl_1_hiz;
    uint32_t cb_blend_control[RADV_DARWIN_GFX3D_MAX_RTS];
    uint32_t sx_mrt_blend_opt[RADV_DARWIN_GFX3D_MAX_RTS];
    uint32_t spi_ps_input_cntl[RADV_DARWIN_GFX3D_MAX_PS_INPUTS];

    radv_darwin_gfx3d_stage_sgprs_v1 vs_sgprs;
    radv_darwin_gfx3d_stage_sgprs_v1 ps_sgprs;
    uint64_t reserved[4];
} radv_darwin_gfx3d_pso_v1;
GM_PM4_STATIC_ASSERT(sizeof(radv_darwin_gfx3d_pso_v1) == 624u,
                     "radv_darwin_gfx3d_pso_v1 must be 624 B");
GM_PM4_STATIC_ASSERT(offsetof(radv_darwin_gfx3d_pso_v1, vs_sgprs) == 400u,
                     "vs_sgprs must start at offset 400");
GM_PM4_STATIC_ASSERT(offsetof(radv_darwin_gfx3d_pso_v1, ps_sgprs) == 496u,
                     "ps_sgprs must start at offset 496");

typedef struct radv_darwin_surface_desc_v1 {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t gc_version;
    uint32_t kind;
    uint32_t vk_format;
    uint32_t width;
    uint32_t height;
    uint32_t samples;
    uint32_t layer_count;
    uint32_t mip_level;
    uint32_t flags;
    uint32_t reserved0;

    uint64_t cb_color_base;
    uint32_t cb_color_view;
    uint32_t cb_color_view2;
    uint32_t cb_color_attrib;
    uint32_t cb_color_fdcc_control;
    uint32_t cb_color_attrib2;
    uint32_t cb_color_attrib3;
    uint32_t cb_color_info;
    uint32_t reserved_cb;

    uint64_t db_z_base;
    uint64_t db_stencil_base;
    uint64_t pa_sc_hiz_base;
    uint32_t db_depth_view;
    uint32_t db_depth_view1;
    uint32_t db_render_override2;
    uint32_t db_render_control;
    uint32_t db_depth_size_xy;
    uint32_t db_z_info;
    uint32_t db_stencil_info;
    uint32_t pa_sc_hiz_info;
    uint32_t pa_sc_hiz_size_xy;
    uint32_t reserved_ds;

    uint64_t reserved[4];
} radv_darwin_surface_desc_v1;
GM_PM4_STATIC_ASSERT(sizeof(radv_darwin_surface_desc_v1) == 184u,
                     "radv_darwin_surface_desc_v1 must be 184 B");
GM_PM4_STATIC_ASSERT(offsetof(radv_darwin_surface_desc_v1, cb_color_base) == 48u,
                     "cb_color_base must start at offset 48");
GM_PM4_STATIC_ASSERT(offsetof(radv_darwin_surface_desc_v1, db_z_base) == 88u,
                     "db_z_base must start at offset 88");

#endif /* RADV_DARWIN_GFX3D_PM4_ABI_V1 */

typedef enum {
    GM_PM4_GFX3D_LOAD_DONT_CARE = 0,
    GM_PM4_GFX3D_LOAD_LOAD      = 1,
    GM_PM4_GFX3D_LOAD_CLEAR     = 2  /* Falls back to RADV unless cleared externally */
} gm_pm4_gfx3d_load_op_t;

typedef enum {
    GM_PM4_GFX3D_STORE_DONT_CARE         = 0,
    GM_PM4_GFX3D_STORE_STORE             = 1,
    GM_PM4_GFX3D_STORE_RESOLVE           = 2, /* Always falls back to RADV */
    GM_PM4_GFX3D_STORE_STORE_AND_RESOLVE = 3  /* Always falls back to RADV */
} gm_pm4_gfx3d_store_op_t;

typedef enum {
    GM_PM4_GFX3D_TOPO_POINT_LIST     = 0,
    GM_PM4_GFX3D_TOPO_LINE_LIST      = 1,
    GM_PM4_GFX3D_TOPO_LINE_STRIP     = 2,
    GM_PM4_GFX3D_TOPO_TRIANGLE_LIST  = 3,
    GM_PM4_GFX3D_TOPO_TRIANGLE_STRIP = 4,
    GM_PM4_GFX3D_TOPO_PATCH_LIST     = 5 /* Unsupported -> RADV fallback */
} gm_pm4_gfx3d_topology_t;

typedef enum {
    GM_PM4_GFX3D_CULL_NONE           = 0,
    GM_PM4_GFX3D_CULL_FRONT          = 1,
    GM_PM4_GFX3D_CULL_BACK           = 2,
    GM_PM4_GFX3D_CULL_FRONT_AND_BACK = 3
} gm_pm4_gfx3d_cull_mode_t;

typedef enum {
    GM_PM4_GFX3D_FRONT_CCW = 0,
    GM_PM4_GFX3D_FRONT_CW  = 1
} gm_pm4_gfx3d_front_face_t;

typedef enum {
    GM_PM4_GFX3D_INDEX_UINT16 = 0,
    GM_PM4_GFX3D_INDEX_UINT32 = 1
} gm_pm4_gfx3d_index_type_t;

/* Vulkan-style viewport (negative height flips Metal Y to GFX12 screen coordinates). */
typedef struct {
    float x;
    float y;
    float width;
    float height;
    float min_depth;
    float max_depth;
    bool  disable_depth_clamp;
} gm_pm4_gfx3d_viewport_t;

static inline gm_pm4_gfx3d_viewport_t gm_pm4_gfx3d_viewport_from_metal(
    double origin_x, double origin_y, double width, double height,
    double znear, double zfar, bool disable_depth_clamp) {
    gm_pm4_gfx3d_viewport_t vp = {
        (float)origin_x,
        (float)(origin_y + height),
        (float)width,
        -(float)height,
        (float)znear,
        (float)zfar,
        disable_depth_clamp
    };
    return vp;
}

typedef struct {
    int32_t  x;
    int32_t  y;
    uint32_t width;
    uint32_t height;
} gm_pm4_gfx3d_scissor_t;

typedef struct {
    uint32_t                          gc_version;
    uint32_t                          render_width;
    uint32_t                          render_height;
    uint32_t                          color_target_count;
    const radv_darwin_surface_desc_v1 *color_targets[RADV_DARWIN_GFX3D_MAX_RTS];
    gm_pm4_gfx3d_load_op_t            color_load_ops[RADV_DARWIN_GFX3D_MAX_RTS];
    gm_pm4_gfx3d_store_op_t           color_store_ops[RADV_DARWIN_GFX3D_MAX_RTS];
    bool                              has_depth_stencil;
    const radv_darwin_surface_desc_v1 *depth_stencil_target;
    gm_pm4_gfx3d_load_op_t            depth_load_op;
    gm_pm4_gfx3d_store_op_t           depth_store_op;
    gm_pm4_gfx3d_load_op_t            stencil_load_op;
    gm_pm4_gfx3d_store_op_t           stencil_store_op;
    uint32_t                          sample_count;
    uint32_t                          layer_count;

    /* Feature guards: any true flag fails closed to RADV with an explicit reason code. */
    bool has_resolve;
    bool uses_mesh_or_object;
    bool uses_tessellation;
    bool uses_geometry_shader;
    bool uses_ray_tracing;
    bool uses_occlusion_query;
    bool uses_transform_feedback;
    bool has_feedback_loop;
    bool uses_programmable_sample_positions;
    bool uses_icb;
    bool uses_multiview;
    bool uses_multi_viewport;

    const char *env_override;       /* NULL => getenv("GARNET_NATIVE_PM4") */
    const char *gfx3d_env_override; /* NULL => getenv("GARNET_NATIVE_PM4_GFX3D") */
} gm_pm4_gfx3d_pass_desc_t;

/* Per-stage user-SGPR resource bindings mapped strictly through RADV's SGPR table. */
typedef struct {
    uint64_t       set_vas[RADV_DARWIN_COMPUTE_MAX_SETS];
    uint32_t       set_valid_mask;
    uint64_t       indirect_desc_va;
    const uint8_t *push_data;
    uint32_t       push_data_size;
    uint64_t       push_const_va;
    uint64_t       dynamic_desc_va;
    uint64_t       dynamic_desc_offset_va;
    uint64_t       vertex_buffers_va; /* VS only */
    uint32_t       ngg_state;         /* VS only */
    uint32_t       ps_state;          /* PS only */
} gm_pm4_gfx3d_stage_bindings_t;

typedef struct {
    gm_pm4_gfx3d_stage_bindings_t vs;
    gm_pm4_gfx3d_stage_bindings_t ps;
} gm_pm4_gfx3d_bindings_t;

typedef struct {
    uint32_t len_dw;
    uint32_t draws_emitted;
    uint32_t indexed_draws_emitted;
    uint32_t indirect_draws_emitted;
    uint32_t pso_elisions;
    uint32_t viewport_elisions;
    uint32_t scissor_elisions;
    uint32_t raster_elisions;
    uint32_t stencil_elisions;
    uint32_t depth_stencil_elisions;
    uint32_t blend_const_elisions;
    uint32_t topology_elisions;
    uint32_t binding_sgpr_elisions;
    uint32_t num_instances_elisions;
    uint32_t index_type_elisions;
    uint32_t hw_ip_type; /* RDNA4N_HW_IP_GFX */
    bool     emitted_clear_state;
    bool     emitted_radv_handoff_barrier;
    bool     emitted_hiz_wa_bop;
    bool     needs_radv_full_state_reemit;
} gm_pm4_gfx3d_build_result_t;

typedef struct {
    struct rdna4n_cs_in hdr;
    struct rdna4n_cs_ib ib;
} gm_pm4_gfx3d_submit_frame_t;

typedef struct {
    uint32_t *buf;
    uint32_t  len_dw;
    uint32_t  cap_dw;
    uint32_t  max_dw;
    bool      growable;
    bool      overflowed;
    uint32_t  gc_version;

    /* Active pass state */
    bool     pass_active;
    bool     pass_ended;
    uint32_t render_w;
    uint32_t render_h;
    uint32_t pass_color_count;
    bool     pass_has_depth;
    bool     pass_has_stencil;
    bool     pass_has_hiz;
    bool     pass_hiz_wa_partial;

    /* Pending desired state (flushed lazily on draw with dirty-state elision) */
    radv_darwin_gfx3d_pso_v1 pending_pso;
    bool     has_pending_pso;

    gm_pm4_gfx3d_viewport_t   pending_viewport;
    bool                      has_pending_viewport;
    gm_pm4_gfx3d_scissor_t    pending_scissor;
    bool                      has_pending_scissor;
    gm_pm4_gfx3d_cull_mode_t  pending_cull;
    gm_pm4_gfx3d_front_face_t pending_front_face;
    bool                      pending_wireframe;
    bool                      has_pending_raster_override;
    uint32_t                  pending_stencil_ref;
    uint32_t                  pending_stencil_read_mask;
    uint32_t                  pending_stencil_write_mask;
    bool                      has_pending_stencil_masks;
    uint32_t                  pending_db_depth_control;
    uint32_t                  pending_db_stencil_control;
    bool                      has_pending_ds_override;
    uint32_t                  pending_blend_const_bits[4];
    bool                      has_pending_blend_const;
    gm_pm4_gfx3d_topology_t   pending_topology;
    bool                      has_pending_topology;

    uint32_t pending_vs_ud[RADV_DARWIN_GFX3D_MAX_USER_SGPRS];
    uint32_t pending_vs_ud_mask;
    uint32_t pending_ps_ud[RADV_DARWIN_GFX3D_MAX_USER_SGPRS];
    uint32_t pending_ps_ud_mask;

    /* Hardware shadow state for dirty-state elision */
    radv_darwin_gfx3d_pso_v1 hw_pso;
    bool     hw_pso_valid;
    uint32_t hw_pa_cl_clip_cntl;
    bool     hw_pa_cl_clip_cntl_valid;

    bool     hw_viewport_valid;
    uint32_t hw_viewport_dw[8];
    uint32_t hw_db_viewport_control;

    bool     hw_scissor_valid;
    uint32_t hw_scissor_tl;
    uint32_t hw_scissor_br;

    bool     hw_pa_su_sc_mode_cntl_valid;
    uint32_t hw_pa_su_sc_mode_cntl;

    bool     hw_ds_ctrl_valid;
    uint32_t hw_db_depth_control;
    uint32_t hw_db_stencil_control;
    bool     hw_db_render_override_valid;
    uint32_t hw_db_render_override;

    bool     hw_stencil_ref_valid;
    uint32_t hw_stencil_ref;
    bool     hw_stencil_masks_valid;
    uint32_t hw_stencil_read_mask;
    uint32_t hw_stencil_write_mask;

    bool     hw_blend_const_valid;
    uint32_t hw_blend_const_bits[4];

    bool     hw_topology_valid;
    uint32_t hw_vgt_prim_type;
    uint32_t hw_vgt_gs_out_prim;

    uint32_t hw_vs_ud[RADV_DARWIN_GFX3D_MAX_USER_SGPRS];
    uint32_t hw_vs_ud_valid_mask;
    uint32_t hw_ps_ud[RADV_DARWIN_GFX3D_MAX_USER_SGPRS];
    uint32_t hw_ps_ud_valid_mask;

    bool     hw_num_instances_valid;
    uint32_t hw_num_instances;
    bool     hw_index_type_valid;
    uint32_t hw_index_type;

    /* Telemetry & handoff status */
    uint32_t draws_emitted;
    uint32_t indexed_draws_emitted;
    uint32_t indirect_draws_emitted;
    uint32_t pso_elisions;
    uint32_t viewport_elisions;
    uint32_t scissor_elisions;
    uint32_t raster_elisions;
    uint32_t stencil_elisions;
    uint32_t depth_stencil_elisions;
    uint32_t blend_const_elisions;
    uint32_t topology_elisions;
    uint32_t binding_sgpr_elisions;
    uint32_t num_instances_elisions;
    uint32_t index_type_elisions;
    bool     emitted_clear_state;
    bool     emitted_radv_handoff_barrier;
    bool     emitted_hiz_wa_bop;
} gm_pm4_gfx3d_encoder_t;

/*
 * Runtime gate for Tier-3 GFX3D PM4.
 * Requires GARNET_NATIVE_PM4 enabled; within GARNET_NATIVE_PM4, GFX3D is ON by
 * default unless explicitly disabled via GARNET_NATIVE_PM4_GFX3D=0|false|off|no.
 */
bool gm_pm4_gfx3d_runtime_enabled(const char *global_env_override,
                                  const char *gfx3d_env_override,
                                  gm_pm4_fallback_reason_t *out_reason);

/* Fail-closed validation of RADV-exported GFX12 surface & PSO templates. */
gm_pm4_status_t gm_pm4_gfx3d_validate_surface(const radv_darwin_surface_desc_v1 *surf,
                                              uint32_t expected_gc_version,
                                              uint32_t expected_kind,
                                              gm_pm4_fallback_reason_t *out_reason);

gm_pm4_status_t gm_pm4_gfx3d_validate_pso(const radv_darwin_gfx3d_pso_v1 *pso,
                                          uint32_t expected_gc_version,
                                          gm_pm4_fallback_reason_t *out_reason);

/* Strict render-pass and PSO eligibility classifiers (fail closed with explicit reason). */
gm_pm4_status_t gm_pm4_gfx3d_check_pass_eligibility(const gm_pm4_gfx3d_pass_desc_t *pass,
                                                    gm_pm4_fallback_reason_t *out_reason);

gm_pm4_status_t gm_pm4_gfx3d_check_pso_eligibility(const radv_darwin_gfx3d_pso_v1 *pso,
                                                   uint32_t expected_gc_version,
                                                   uint32_t pass_color_count,
                                                   gm_pm4_fallback_reason_t *out_reason);

/* Encoder lifecycle (caller-owned fixed IB or heap-growable IB up to GM_GFX12_MAX_IB_DWORDS). */
gm_pm4_status_t gm_pm4_gfx3d_encoder_init_fixed(gm_pm4_gfx3d_encoder_t *enc,
                                                uint32_t gc_version,
                                                uint32_t *ib_buf,
                                                uint32_t cap_dw);
gm_pm4_status_t gm_pm4_gfx3d_encoder_init_growable(gm_pm4_gfx3d_encoder_t *enc,
                                                   uint32_t gc_version,
                                                   uint32_t initial_cap_dw,
                                                   uint32_t max_dw);
void gm_pm4_gfx3d_encoder_destroy(gm_pm4_gfx3d_encoder_t *enc);

/* Begins render pass: validates pass, emits CONTEXT_CONTROL, CLEAR_STATE, CB/DB/HiZ, scissors. */
gm_pm4_status_t gm_pm4_gfx3d_begin_pass(gm_pm4_gfx3d_encoder_t *enc,
                                        const gm_pm4_gfx3d_pass_desc_t *pass,
                                        gm_pm4_fallback_reason_t *out_reason);

/* State setters (dirty-tracked; elide duplicate PM4 packets across consecutive draws). */
gm_pm4_status_t gm_pm4_gfx3d_set_pso(gm_pm4_gfx3d_encoder_t *enc,
                                     const radv_darwin_gfx3d_pso_v1 *pso,
                                     gm_pm4_fallback_reason_t *out_reason);
gm_pm4_status_t gm_pm4_gfx3d_set_viewport(gm_pm4_gfx3d_encoder_t *enc,
                                          const gm_pm4_gfx3d_viewport_t *vp);
gm_pm4_status_t gm_pm4_gfx3d_set_scissor(gm_pm4_gfx3d_encoder_t *enc,
                                         const gm_pm4_gfx3d_scissor_t *scissor);
gm_pm4_status_t gm_pm4_gfx3d_set_cull_and_front_face(gm_pm4_gfx3d_encoder_t *enc,
                                                     gm_pm4_gfx3d_cull_mode_t cull,
                                                     gm_pm4_gfx3d_front_face_t front_face,
                                                     bool wireframe);
gm_pm4_status_t gm_pm4_gfx3d_set_stencil_ref_masks(gm_pm4_gfx3d_encoder_t *enc,
                                                   uint8_t front_ref,
                                                   uint8_t back_ref,
                                                   uint8_t front_read_mask,
                                                   uint8_t back_read_mask,
                                                   uint8_t front_write_mask,
                                                   uint8_t back_write_mask);
gm_pm4_status_t gm_pm4_gfx3d_set_depth_stencil_override(gm_pm4_gfx3d_encoder_t *enc,
                                                        uint32_t db_depth_control,
                                                        uint32_t db_stencil_control);
gm_pm4_status_t gm_pm4_gfx3d_set_blend_constants(gm_pm4_gfx3d_encoder_t *enc,
                                                 const float rgba[4]);
gm_pm4_status_t gm_pm4_gfx3d_set_primitive_topology(gm_pm4_gfx3d_encoder_t *enc,
                                                    gm_pm4_gfx3d_topology_t topology,
                                                    gm_pm4_fallback_reason_t *out_reason);
gm_pm4_status_t gm_pm4_gfx3d_set_bindings(gm_pm4_gfx3d_encoder_t *enc,
                                          const gm_pm4_gfx3d_bindings_t *bindings,
                                          gm_pm4_fallback_reason_t *out_reason);

/* Draw packet emitters (flush only dirty hardware state before draw). */
gm_pm4_status_t gm_pm4_gfx3d_draw(gm_pm4_gfx3d_encoder_t *enc,
                                  uint32_t vertex_count,
                                  uint32_t instance_count,
                                  uint32_t first_vertex,
                                  uint32_t first_instance,
                                  gm_pm4_fallback_reason_t *out_reason);

gm_pm4_status_t gm_pm4_gfx3d_draw_indexed(gm_pm4_gfx3d_encoder_t *enc,
                                          uint64_t index_va,
                                          uint32_t max_index_count,
                                          gm_pm4_gfx3d_index_type_t index_type,
                                          uint32_t index_count,
                                          uint32_t instance_count,
                                          int32_t  vertex_offset,
                                          uint32_t first_instance,
                                          gm_pm4_fallback_reason_t *out_reason);

gm_pm4_status_t gm_pm4_gfx3d_draw_indirect(gm_pm4_gfx3d_encoder_t *enc,
                                           uint64_t indirect_va,
                                           uint32_t draw_count,
                                           uint32_t stride,
                                           uint64_t count_va,
                                           gm_pm4_fallback_reason_t *out_reason);

gm_pm4_status_t gm_pm4_gfx3d_draw_indexed_indirect(gm_pm4_gfx3d_encoder_t *enc,
                                                   uint64_t index_va,
                                                   uint32_t max_index_count,
                                                   gm_pm4_gfx3d_index_type_t index_type,
                                                   uint64_t indirect_va,
                                                   uint32_t draw_count,
                                                   uint32_t stride,
                                                   uint64_t count_va,
                                                   gm_pm4_fallback_reason_t *out_reason);

/*
 * Emits full GFX12 PM4 -> RADV handoff barrier:
 * VGT_FLUSH + PS_PARTIAL_FLUSH + DB_CACHE_FLUSH_AND_INV + CACHE_FLUSH_AND_INV +
 * ACQUIRE_MEM(0x1C3F1) + PFP_SYNC_ME + CLEAR_STATE.
 */
gm_pm4_status_t gm_pm4_gfx3d_emit_radv_handoff_barrier(gm_pm4_gfx3d_encoder_t *enc);

/* Ends render pass: emits RADV handoff barrier, optional 64-bit timeline fence, 8-dword pad. */
gm_pm4_status_t gm_pm4_gfx3d_end_pass(gm_pm4_gfx3d_encoder_t *enc,
                                      bool emit_fence,
                                      uint64_t fence_gpu_va,
                                      uint64_t timeline_value,
                                      bool fence_interrupt,
                                      gm_pm4_gfx3d_build_result_t *out_result);

/* Frames RDNA4N_SEL_SUBMIT payload for a finalized GFX3D IB (RDNA4N_HW_IP_GFX). */
gm_pm4_status_t gm_pm4_gfx3d_frame_submit(const gm_pm4_gfx3d_build_result_t *built,
                                          uint32_t ctx_id,
                                          uint64_t ib_gpu_va,
                                          bool has_fence,
                                          uint32_t fence_handle,
                                          uint32_t fence_offset,
                                          gm_pm4_gfx3d_submit_frame_t *out_frame);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_PM4_GM_PM4_GFX3D_H */
