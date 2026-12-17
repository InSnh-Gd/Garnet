/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_pm4_gfx3d.c - Host ASan+UBSan tests for Tier-3 GFX3D PM4 builder
 * (gm_pm4_gfx3d) and graphics ELF64 shader cache extensions.
 */
#include "pm4/gm_pm4_gfx3d.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg) do {                                                        \
    ++g_checks;                                                                      \
    if (!(cond)) {                                                                   \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));              \
        ++g_failures;                                                                \
    }                                                                                \
} while (0)

static uint32_t f32_bits(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t encode_gfx12_rsrc2(uint32_t user_sgprs, bool scratch) {
    uint32_t r = ((user_sgprs & 0x1Fu) << 1) | (((user_sgprs >> 5) & 0x1u) << 27);
    if (scratch) r |= GM_GFX12_RSRC2_SCRATCH_EN;
    return r;
}

static void init_empty_stage_sgprs(radv_darwin_gfx3d_stage_sgprs_v1 *s) {
    memset(s, 0, sizeof(*s));
    for (uint32_t i = 0u; i < RADV_DARWIN_COMPUTE_MAX_SETS; ++i) {
        s->descriptor_sets[i].sgpr_idx = -1;
    }
    s->indirect_descriptors.sgpr_idx = -1;
    s->push_constants.sgpr_idx = -1;
    s->inline_push_constants.sgpr_idx = -1;
    s->dynamic_descriptors.sgpr_idx = -1;
    s->dynamic_descriptors_offset_addr.sgpr_idx = -1;
    s->vs_vertex_buffers.sgpr_idx = -1;
    s->vs_base_vertex_start_instance.sgpr_idx = -1;
    s->ngg_lds_layout.sgpr_idx = -1;
    s->ngg_state.sgpr_idx = -1;
    s->ps_state.sgpr_idx = -1;
    s->view_index.sgpr_idx = -1;
    s->reserved_loc.sgpr_idx = -1;
}

static radv_darwin_surface_desc_v1 make_color_surface(uint32_t gc, uint64_t va_256b_aligned,
                                                      uint32_t w, uint32_t h, bool with_dcc) {
    radv_darwin_surface_desc_v1 s;
    memset(&s, 0, sizeof(s));
    s.abi_version = RADV_DARWIN_SURFACE_PM4_ABI_V1;
    s.struct_size = sizeof(s);
    s.gc_version = gc;
    s.kind = RADV_DARWIN_SURFACE_COLOR;
    s.vk_format = 44u; /* VK_FORMAT_B8G8R8A8_UNORM */
    s.width = w;
    s.height = h;
    s.samples = 1u;
    s.layer_count = 1u;
    s.flags = with_dcc ? RADV_DARWIN_SURF_F_HAS_DCC : RADV_DARWIN_SURF_F_LINEAR;
    s.cb_color_base = va_256b_aligned >> 8;
    s.cb_color_view = 0x00000000u;
    s.cb_color_view2 = 0x00000000u;
    s.cb_color_attrib = 0x11223344u;
    s.cb_color_fdcc_control = with_dcc ? 0x00000015u : GM_CB_FDCC_FRAGMENT_COMPRESS_DISABLE;
    s.cb_color_attrib2 = ((w - 1u) & 0x3FFFu) | (((h - 1u) & 0x3FFFu) << 14);
    s.cb_color_attrib3 = 0x00000001u;
    s.cb_color_info = 0x0000802Au;
    return s;
}

static radv_darwin_surface_desc_v1 make_ds_surface(uint32_t gc, uint64_t z_va, uint64_t s_va,
                                                   uint64_t hiz_va, uint32_t w, uint32_t h,
                                                   bool hiz_wa_partial) {
    radv_darwin_surface_desc_v1 s;
    memset(&s, 0, sizeof(s));
    s.abi_version = RADV_DARWIN_SURFACE_PM4_ABI_V1;
    s.struct_size = sizeof(s);
    s.gc_version = gc;
    s.kind = RADV_DARWIN_SURFACE_DEPTH_STENCIL;
    s.vk_format = 130u; /* VK_FORMAT_D32_SFLOAT_S8_UINT */
    s.width = w;
    s.height = h;
    s.samples = 1u;
    s.layer_count = 1u;
    s.flags = RADV_DARWIN_SURF_F_HAS_DEPTH | RADV_DARWIN_SURF_F_HAS_STENCIL;
    if (hiz_va != 0ull) {
        s.flags |= RADV_DARWIN_SURF_F_HAS_HIZ;
        if (hiz_wa_partial) s.flags |= RADV_DARWIN_SURF_F_HIZ_WA_PARTIAL;
    }
    s.db_z_base = z_va >> 8;
    s.db_stencil_base = s_va >> 8;
    s.pa_sc_hiz_base = hiz_va >> 8;
    s.db_depth_view = 0x00000000u;
    s.db_depth_view1 = 0x00000000u;
    s.db_render_override2 = GM_DB_RENDER_OVERRIDE2_CENTROID_MODE_1;
    s.db_render_control = 0x00000000u;
    s.db_depth_size_xy = ((w - 1u) & 0x3FFFu) | (((h - 1u) & 0x3FFFu) << 16);
    s.db_z_info = 0x00000003u;
    s.db_stencil_info = 0x00000001u;
    s.pa_sc_hiz_info = (hiz_va != 0ull) ? 0x00000001u : 0u;
    s.pa_sc_hiz_size_xy = (hiz_va != 0ull) ? (((w - 1u) & 0x3FFFu) | (((h - 1u) & 0x3FFFu) << 16)) : 0u;
    return s;
}

static radv_darwin_gfx3d_pso_v1 make_valid_pso(uint32_t gc, uint32_t color_count, bool with_bindings) {
    radv_darwin_gfx3d_pso_v1 p;
    memset(&p, 0, sizeof(p));
    p.abi_version = RADV_DARWIN_GFX3D_PM4_ABI_V1;
    p.struct_size = sizeof(p);
    p.gc_version = gc;
    p.address32_hi = 0x00000010u;
    p.pipeline_hash = 0xCAFEBABE12345678ull;
    p.flags = RADV_DARWIN_GFX3D_F_VS_WAVE32 | RADV_DARWIN_GFX3D_F_PS_WAVE32 |
              RADV_DARWIN_GFX3D_F_NGG_PASSTHRU | RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE |
              RADV_DARWIN_GFX3D_F_USES_DRAW_ID;
    p.color_target_count = color_count;

    p.vs_code_va = 0x0000001000200000ull;
    p.vs_code_size = 512u;
    p.vs_exec_size = 448u;
    p.vs_rsrc1 = 0x002C0041u;
    p.vs_rsrc4 = 0x00000004u;
    p.vs_ngg_lds_layout_val = 0x00000040u;

    p.ps_code_va = 0x0000001000300000ull;
    p.ps_code_size = 384u;
    p.ps_exec_size = 320u;
    p.ps_rsrc1 = 0x002C0042u;
    p.ps_rsrc4 = 0x00000008u;
    p.ps_num_inputs = 2u;

    p.spi_shader_gs_out_config_ps = 0x00000002u;
    p.pa_cl_vs_out_cntl = 0x00000001u;
    p.vgt_gs_instance_cnt = 0x00000000u;
    p.spi_shader_idx_format = 0x00000000u;
    p.spi_shader_pos_format = 0x00000004u;
    p.ge_max_output_per_subgroup = 0x00800080u;
    p.ge_ngg_subgrp_cntl = 0x00000080u;
    p.ge_cntl = 0x00000100u;
    p.vgt_primitiveid_en = 0x00000000u;
    p.vgt_shader_stages_en = GM_VGT_STAGES_GS_EN | GM_VGT_STAGES_GS_W32_EN;
    p.vgt_draw_payload_cntl = 0x00000000u;
    p.spi_ps_in_control = 0x00000002u;
    p.spi_shader_z_format = 0x00000000u;
    p.spi_shader_col_format = 0x00000004u;
    p.spi_baryc_cntl = 0x00000000u;
    p.spi_ps_input_ena = GM_SPI_PS_INPUT_LINEAR_CENTER_ENA;
    p.spi_ps_input_addr = GM_SPI_PS_INPUT_LINEAR_CENTER_ENA;
    p.db_shader_control = GM_DB_Z_ORDER_EARLY_Z_THEN_LATE_Z | GM_DB_ALPHA_TO_MASK_DISABLE;
    p.pa_sc_hisz_control = 0x00000001u;
    p.cb_target_mask = 0x0000000Fu;
    p.cb_shader_mask = 0x0000000Fu;
    p.cb_color_control = GM_CB_COLOR_CONTROL_NORMAL_COPY;
    p.db_depth_control = 0x00000036u; /* Z_ENABLE | Z_WRITE_ENABLE | LESS */
    p.db_stencil_control = 0x00000000u;
    p.pa_cl_clip_cntl = 0x00080000u; /* DX_CLIP_SPACE_DEF */
    p.pa_su_sc_mode_cntl = 0x00000000u;
    p.pa_sc_mode_cntl_1_no_hiz = GM_PA_SC_MODE1_WALK_DEFAULTS | (1u << 26);
    p.pa_sc_mode_cntl_1_hiz = GM_PA_SC_MODE1_WALK_DEFAULTS;
    for (uint32_t i = 0u; i < color_count && i < RADV_DARWIN_GFX3D_MAX_RTS; ++i) {
        p.cb_blend_control[i] = gm_gfx12_cb_blend_control(false, 0u, 0u, 0u, 0u);
        p.sx_mrt_blend_opt[i] = 0x00000007u;
    }
    p.spi_ps_input_cntl[0] = 0x00000000u;
    p.spi_ps_input_cntl[1] = 0x00000001u;

    init_empty_stage_sgprs(&p.vs_sgprs);
    init_empty_stage_sgprs(&p.ps_sgprs);

    if (with_bindings) {
        p.flags |= RADV_DARWIN_GFX3D_F_HAS_VERTEX_BUFFERS;
        p.vs_sgprs.descriptor_sets_enabled = (1u << 0);
        p.vs_sgprs.descriptor_sets[0] = (radv_darwin_user_sgpr_loc_v1){ 0, 1 };
        p.vs_sgprs.vs_vertex_buffers = (radv_darwin_user_sgpr_loc_v1){ 1, 1 };
        p.vs_sgprs.inline_push_constants = (radv_darwin_user_sgpr_loc_v1){ 2, 2 };
        p.vs_inline_push_constant_mask = 0x3ull;
        p.vs_sgprs.vs_base_vertex_start_instance = (radv_darwin_user_sgpr_loc_v1){ 4, 3 };
        p.vs_sgprs.ngg_lds_layout = (radv_darwin_user_sgpr_loc_v1){ 7, 1 };
        p.vs_num_user_sgprs = 8u;
        p.vs_rsrc2 = encode_gfx12_rsrc2(8u, false);

        p.ps_sgprs.descriptor_sets_enabled = (1u << 0);
        p.ps_sgprs.descriptor_sets[0] = (radv_darwin_user_sgpr_loc_v1){ 0, 1 };
        p.ps_sgprs.push_constants = (radv_darwin_user_sgpr_loc_v1){ 1, 1 };
        p.ps_num_user_sgprs = 2u;
        p.ps_rsrc2 = encode_gfx12_rsrc2(2u, false);
    } else {
        p.vs_sgprs.vs_base_vertex_start_instance = (radv_darwin_user_sgpr_loc_v1){ 0, 3 };
        p.vs_sgprs.ngg_lds_layout = (radv_darwin_user_sgpr_loc_v1){ 3, 1 };
        p.vs_num_user_sgprs = 4u;
        p.vs_rsrc2 = encode_gfx12_rsrc2(4u, false);

        p.ps_num_user_sgprs = 0u;
        p.ps_rsrc2 = encode_gfx12_rsrc2(0u, false);
    }
    return p;
}

static gm_pm4_gfx3d_pass_desc_t make_valid_pass(const radv_darwin_surface_desc_v1 *col0,
                                                const radv_darwin_surface_desc_v1 *ds) {
    gm_pm4_gfx3d_pass_desc_t pass;
    memset(&pass, 0, sizeof(pass));
    pass.gc_version = GM_PM4_GC_12_0_0_NAVI44;
    pass.render_width = 1920u;
    pass.render_height = 1080u;
    pass.color_target_count = col0 ? 1u : 0u;
    pass.color_targets[0] = col0;
    pass.color_load_ops[0] = GM_PM4_GFX3D_LOAD_LOAD;
    pass.color_store_ops[0] = GM_PM4_GFX3D_STORE_STORE;
    pass.has_depth_stencil = ds != NULL;
    pass.depth_stencil_target = ds;
    pass.depth_load_op = GM_PM4_GFX3D_LOAD_LOAD;
    pass.depth_store_op = GM_PM4_GFX3D_STORE_STORE;
    pass.stencil_load_op = GM_PM4_GFX3D_LOAD_DONT_CARE;
    pass.stencil_store_op = GM_PM4_GFX3D_STORE_DONT_CARE;
    pass.sample_count = 1u;
    pass.layer_count = 1u;
    pass.env_override = "1";
    pass.gfx3d_env_override = NULL; /* Default ON inside GARNET_NATIVE_PM4=1 */
    return pass;
}

/* ---- Minimal PM4 Type-3 packet stream verifier ---- */
typedef struct {
    uint32_t pkt_count;
    uint32_t nop1_count;
    uint32_t clear_state_count;
    uint32_t context_control_count;
    uint32_t draw_auto_count;
    uint32_t draw_index_2_count;
    uint32_t draw_indirect_multi_count;
    uint32_t draw_index_indirect_multi_count;
    uint32_t num_instances_count;
    uint32_t set_base_count;
    uint32_t index_base_count;
    uint32_t index_buf_size_count;
    uint32_t release_mem_count;
    uint32_t release_mem_bop_count;
    uint32_t acquire_mem_count;
    uint32_t pfp_sync_me_count;
    uint32_t vgt_flush_count;
    uint32_t ps_partial_flush_count;
    uint32_t db_flush_count;
    uint32_t cb_flush_count;
    uint32_t sh_writes;
    uint32_t ctx_writes;
    uint32_t ucfg_writes;
    uint32_t vgt_prim_type_writes;
    uint32_t vgt_index_type_writes;
    uint32_t last_acquire_gcr;
    uint32_t last_vgt_index_type;
    uint32_t last_vgt_prim_type;
    uint32_t last_num_instances;
    uint32_t last_ctx_vals[1024];
    bool     seen_ctx[1024];
    uint32_t last_sh_vals[1024];
    bool     seen_sh[1024];
} pm4_scan_t;

static bool scan_pm4_ib(const uint32_t *ib, uint32_t len_dw, pm4_scan_t *out) {
    memset(out, 0, sizeof(*out));
    uint32_t pos = 0u;
    while (pos < len_dw) {
        uint32_t hdr = ib[pos];
        if (hdr == GM_PM4_PKT3_NOP1) {
            ++out->nop1_count;
            ++pos;
            continue;
        }
        if ((hdr >> 30) != GM_PM4_TYPE3) return false;
        uint32_t count_m1 = (hdr >> 16) & 0x3FFFu;
        uint32_t op = (hdr >> 8) & 0xFFu;
        uint32_t pkt_dw = count_m1 + 2u;
        if (pos + pkt_dw > len_dw) return false;
        ++out->pkt_count;

        switch (op) {
            case GM_PM4_OP_CONTEXT_CONTROL:
                ++out->context_control_count;
                break;
            case GM_PM4_OP_CLEAR_STATE:
                ++out->clear_state_count;
                break;
            case GM_PM4_OP_DRAW_INDEX_AUTO:
                ++out->draw_auto_count;
                break;
            case GM_PM4_OP_DRAW_INDEX_2:
                ++out->draw_index_2_count;
                break;
            case GM_PM4_OP_DRAW_INDIRECT_MULTI:
                ++out->draw_indirect_multi_count;
                break;
            case GM_PM4_OP_DRAW_INDEX_INDIRECT_MULTI:
                ++out->draw_index_indirect_multi_count;
                break;
            case GM_PM4_OP_NUM_INSTANCES:
                ++out->num_instances_count;
                out->last_num_instances = ib[pos + 1u];
                break;
            case GM_PM4_OP_SET_BASE:
                ++out->set_base_count;
                break;
            case GM_PM4_OP_INDEX_BASE:
                ++out->index_base_count;
                break;
            case GM_PM4_OP_INDEX_BUFFER_SIZE:
                ++out->index_buf_size_count;
                break;
            case GM_PM4_OP_RELEASE_MEM:
                ++out->release_mem_count;
                if (pkt_dw == 8u &&
                    (ib[pos + 1u] & 0x3Fu) == GM_GFX12_EVENT_BOTTOM_OF_PIPE_TS &&
                    ib[pos + 2u] == 0u) {
                    ++out->release_mem_bop_count;
                }
                break;
            case GM_PM4_OP_ACQUIRE_MEM:
                ++out->acquire_mem_count;
                if (pkt_dw == 8u) out->last_acquire_gcr = ib[pos + 7u];
                break;
            case GM_PM4_OP_PFP_SYNC_ME:
                ++out->pfp_sync_me_count;
                break;
            case GM_PM4_OP_EVENT_WRITE:
                if (ib[pos + 1u] == GM_GFX12_EVENT_WORD_VGT_FLUSH) ++out->vgt_flush_count;
                if (ib[pos + 1u] == GM_GFX12_EVENT_WORD_PS_PARTIAL_FLUSH) ++out->ps_partial_flush_count;
                if (ib[pos + 1u] == GM_GFX12_EVENT_WORD_DB_CACHE_FLUSH_AND_INV) ++out->db_flush_count;
                if (ib[pos + 1u] == GM_GFX12_EVENT_WORD_CACHE_FLUSH_AND_INV) ++out->cb_flush_count;
                break;
            case GM_PM4_OP_SET_SH_REG: {
                uint32_t off = ib[pos + 1u] & 0xFFFFu;
                for (uint32_t k = 0u; k < count_m1; ++k) {
                    ++out->sh_writes;
                    if (off + k < 1024u) {
                        out->last_sh_vals[off + k] = ib[pos + 2u + k];
                        out->seen_sh[off + k] = true;
                    }
                }
                break;
            }
            case GM_PM4_OP_SET_CONTEXT_REG: {
                uint32_t off = ib[pos + 1u] & 0xFFFFu;
                for (uint32_t k = 0u; k < count_m1; ++k) {
                    ++out->ctx_writes;
                    if (off + k < 1024u) {
                        out->last_ctx_vals[off + k] = ib[pos + 2u + k];
                        out->seen_ctx[off + k] = true;
                    }
                }
                break;
            }
            case GM_PM4_OP_SET_UCONFIG_REG:
                out->ucfg_writes += count_m1;
                break;
            case GM_PM4_OP_SET_UCONFIG_REG_INDEX: {
                uint32_t off = ib[pos + 1u] & 0xFFFFu;
                uint32_t idx = (ib[pos + 1u] >> 28) & 0xFu;
                out->ucfg_writes += count_m1;
                if (off == gm_gfx12_ucfg_reg_off(GM_R_030908_VGT_PRIMITIVE_TYPE) &&
                    idx == GM_UCFG_REG_IDX_PRIM_TYPE) {
                    ++out->vgt_prim_type_writes;
                    out->last_vgt_prim_type = ib[pos + 2u];
                }
                if (off == gm_gfx12_ucfg_reg_off(GM_R_03090C_VGT_INDEX_TYPE) &&
                    idx == GM_UCFG_REG_IDX_INDEX_TYPE) {
                    ++out->vgt_index_type_writes;
                    out->last_vgt_index_type = ib[pos + 2u];
                }
                break;
            }
            default:
                break;
        }
        pos += pkt_dw;
    }
    return pos == len_dw;
}

/* ---- 1. Runtime gate & fail-closed eligibility matrix ---- */
static void test_runtime_and_eligibility_matrix(void) {
    gm_pm4_fallback_reason_t reason = GM_PM4_FB_NONE;

    CHECK(!gm_pm4_gfx3d_runtime_enabled("0", NULL, &reason) && reason == GM_PM4_FB_KILL_SWITCH,
          "GARNET_NATIVE_PM4=0 disables GFX3D");
    CHECK(gm_pm4_gfx3d_runtime_enabled("1", NULL, &reason) && reason == GM_PM4_FB_NONE,
          "GARNET_NATIVE_PM4=1 enables GFX3D by default");
    CHECK(!gm_pm4_gfx3d_runtime_enabled("1", "0", &reason) && reason == GM_PM4_FB_GFX3D_KILL_SWITCH,
          "GARNET_NATIVE_PM4_GFX3D=0 kill-switch disables GFX3D");
    CHECK(!gm_pm4_gfx3d_runtime_enabled("1", "false", &reason) && reason == GM_PM4_FB_GFX3D_KILL_SWITCH,
          "GARNET_NATIVE_PM4_GFX3D=false disables GFX3D");
    CHECK(!gm_pm4_gfx3d_runtime_enabled("1", "OFF", &reason) && reason == GM_PM4_FB_GFX3D_KILL_SWITCH,
          "GARNET_NATIVE_PM4_GFX3D=OFF disables GFX3D");
    CHECK(gm_pm4_gfx3d_runtime_enabled("1", "1", &reason) && reason == GM_PM4_FB_NONE,
          "GARNET_NATIVE_PM4_GFX3D=1 enables GFX3D");

    radv_darwin_surface_desc_v1 col0 = make_color_surface(GM_PM4_GC_12_0_0_NAVI44,
                                                          0x0000001001000000ull, 1920u, 1080u, true);
    radv_darwin_surface_desc_v1 ds = make_ds_surface(GM_PM4_GC_12_0_0_NAVI44,
                                                     0x0000001002000000ull, 0x0000001003000000ull,
                                                     0x0000001004000000ull, 1920u, 1080u, false);

    gm_pm4_gfx3d_pass_desc_t base = make_valid_pass(&col0, &ds);
    CHECK(gm_pm4_gfx3d_check_pass_eligibility(&base, &reason) == GM_PM4_OK && reason == GM_PM4_FB_NONE,
          "valid color+DS pass admitted");

    /* Kill-switch */
    {
        gm_pm4_gfx3d_pass_desc_t p = base;
        p.gfx3d_env_override = "0";
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_KILL_SWITCH, "pass kill-switch");
    }
    /* Mesh / Object / Tess / GS / RT */
    {
        gm_pm4_gfx3d_pass_desc_t p = base; p.uses_mesh_or_object = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE, "reject mesh/object");
        p = base; p.uses_tessellation = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE, "reject tessellation");
        p = base; p.uses_geometry_shader = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE, "reject geometry shader");
        p = base; p.uses_ray_tracing = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE, "reject ray tracing");
    }
    /* ICB, Occlusion query, XFB, feedback loop */
    {
        gm_pm4_gfx3d_pass_desc_t p = base; p.uses_icb = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_INDIRECT_CMD_BUFFER, "reject ICB");
        p = base; p.uses_occlusion_query = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_QUERY_OR_XFB, "reject occlusion query");
        p = base; p.uses_transform_feedback = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_QUERY_OR_XFB, "reject transform feedback");
        p = base; p.has_feedback_loop = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_FEEDBACK_LOOP, "reject depth/stencil feedback loop");
    }
    /* MSAA, resolve, CLEAR load op, MRT > 4, 0 targets, multiview, non-GFX12 */
    {
        gm_pm4_gfx3d_pass_desc_t p = base; p.sample_count = 4u;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE, "reject MSAA 4x");
        p = base; p.has_resolve = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE, "reject resolve");
        p = base; p.color_store_ops[0] = GM_PM4_GFX3D_STORE_RESOLVE;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE, "reject STORE_RESOLVE");
        p = base; p.color_load_ops[0] = GM_PM4_GFX3D_LOAD_CLEAR;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_LOAD_STORE, "reject color LOAD_CLEAR");
        p = base; p.depth_load_op = GM_PM4_GFX3D_LOAD_CLEAR;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_LOAD_STORE, "reject depth LOAD_CLEAR");
        p = base; p.color_target_count = 5u;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_MRT, "reject MRT > 4");
        p = base; p.color_target_count = 0u; p.has_depth_stencil = false;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_MRT, "reject 0 attachments");
        p = base; p.uses_multiview = true;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STATE, "reject multiview");
        p = base; p.gc_version = 0x0B0000u;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_UNSUPPORTED_GPU, "reject non-GFX12");
        p = base; p.color_targets[0] = NULL;
        CHECK(gm_pm4_gfx3d_check_pass_eligibility(&p, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE, "reject null surface desc");
    }

    /* Confirm begin_pass writes ZERO dwords on rejected pass */
    {
        uint32_t ib[64];
        gm_pm4_gfx3d_encoder_t enc;
        CHECK(gm_pm4_gfx3d_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44, ib, 64u) == GM_PM4_OK,
              "fixed init ok");
        gm_pm4_gfx3d_pass_desc_t p = base;
        p.uses_mesh_or_object = true;
        CHECK(gm_pm4_gfx3d_begin_pass(&enc, &p, &reason) == GM_PM4_FALLBACK_RADV &&
              enc.len_dw == 0u && !enc.pass_active,
              "rejected begin_pass emits 0 dwords");
    }

    /* PSO fail-closed rejections */
    {
        radv_darwin_gfx3d_pso_v1 pso = make_valid_pso(GM_PM4_GC_12_0_0_NAVI44, 1u, true);
        CHECK(gm_pm4_gfx3d_check_pso_eligibility(&pso, GM_PM4_GC_12_0_0_NAVI44, 1u, &reason) == GM_PM4_OK,
              "valid PSO admitted");

        radv_darwin_gfx3d_pso_v1 bad = pso; bad.vs_rsrc2 |= GM_GFX12_RSRC2_SCRATCH_EN;
        CHECK(gm_pm4_gfx3d_check_pso_eligibility(&bad, GM_PM4_GC_12_0_0_NAVI44, 1u, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_SCRATCH_REQUIRED, "reject scratch PSO");

        bad = pso; bad.flags |= RADV_DARWIN_GFX3D_F_DUAL_SRC_BLEND;
        CHECK(gm_pm4_gfx3d_check_pso_eligibility(&bad, GM_PM4_GC_12_0_0_NAVI44, 1u, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STATE, "reject dual-src blend");

        bad = pso; bad.flags |= RADV_DARWIN_GFX3D_F_LOGIC_OP;
        CHECK(gm_pm4_gfx3d_check_pso_eligibility(&bad, GM_PM4_GC_12_0_0_NAVI44, 1u, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STATE, "reject logic op");

        bad = pso; bad.color_target_count = 2u;
        CHECK(gm_pm4_gfx3d_check_pso_eligibility(&bad, GM_PM4_GC_12_0_0_NAVI44, 1u, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_MRT, "reject PSO MRT > pass MRT");

        bad = pso; bad.vs_num_user_sgprs = 32u; bad.vs_rsrc2 = encode_gfx12_rsrc2(32u, false);
        CHECK(gm_pm4_gfx3d_check_pso_eligibility(&bad, GM_PM4_GC_12_0_0_NAVI44, 1u, &reason) == GM_PM4_OK,
              "GFX12 USER_SGPR_MSB bit 27 == 32 accepted");

        bad = pso; bad.vs_num_user_sgprs = 32u; bad.vs_rsrc2 = (1u << 30); /* wrong bit (compute bit 30) */
        CHECK(gm_pm4_gfx3d_check_pso_eligibility(&bad, GM_PM4_GC_12_0_0_NAVI44, 1u, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_UNSUPPORTED_USER_SGPR, "reject mismatched GFX12 USER_SGPR_MSB");
    }
}

/* ---- 2. Dirty-state elision & CB/DB/FDCC/HiZ/dynamic register emission ---- */
static void test_dirty_state_elision_and_registers(void) {
    radv_darwin_surface_desc_v1 col0 = make_color_surface(GM_PM4_GC_12_0_0_NAVI44,
                                                          0x0000001001000000ull, 1920u, 1080u, true);
    radv_darwin_surface_desc_v1 col1 = make_color_surface(GM_PM4_GC_12_0_0_NAVI44,
                                                          0x0000001001800000ull, 1920u, 1080u, false);
    radv_darwin_surface_desc_v1 ds = make_ds_surface(GM_PM4_GC_12_0_0_NAVI44,
                                                     0x0000001002000000ull, 0x0000001003000000ull,
                                                     0x0000001004000000ull, 1920u, 1080u, false);
    gm_pm4_gfx3d_pass_desc_t pass = make_valid_pass(&col0, &ds);
    pass.color_target_count = 2u;
    pass.color_targets[1] = &col1;
    pass.color_load_ops[1] = GM_PM4_GFX3D_LOAD_DONT_CARE;
    pass.color_store_ops[1] = GM_PM4_GFX3D_STORE_STORE;

    radv_darwin_gfx3d_pso_v1 pso = make_valid_pso(GM_PM4_GC_12_0_0_NAVI44, 2u, true);

    gm_pm4_gfx3d_encoder_t enc;
    CHECK(gm_pm4_gfx3d_encoder_init_growable(&enc, GM_PM4_GC_12_0_0_NAVI44, 128u, 4096u) == GM_PM4_OK,
          "growable init");

    gm_pm4_fallback_reason_t reason = GM_PM4_FB_NONE;
    CHECK(gm_pm4_gfx3d_begin_pass(&enc, &pass, &reason) == GM_PM4_OK, "begin_pass MRT2+DS+HiZ");
    CHECK(gm_pm4_gfx3d_set_pso(&enc, &pso, &reason) == GM_PM4_OK, "set_pso");

    /* Drawing before set_bindings must fail closed (PSO requires descriptor/VB/inline PC SGPRs). */
    CHECK(gm_pm4_gfx3d_set_primitive_topology(&enc, GM_PM4_GFX3D_TOPO_TRIANGLE_LIST, &reason) == GM_PM4_OK,
          "set topology");
    uint32_t len_before_missing_bind = enc.len_dw;
    CHECK(gm_pm4_gfx3d_draw(&enc, 3u, 1u, 0u, 0u, &reason) == GM_PM4_FALLBACK_RADV &&
          reason == GM_PM4_FB_UNSUPPORTED_USER_SGPR &&
          enc.len_dw == len_before_missing_bind,
          "draw without required bindings fails closed with 0 dwords");

    /* Wrong address32_hi must fail closed. */
    uint32_t pc_words[2] = { 0x11112222u, 0x33334444u };
    gm_pm4_gfx3d_bindings_t binds;
    memset(&binds, 0, sizeof(binds));
    binds.vs.set_valid_mask = 1u;
    binds.vs.set_vas[0] = 0x0000002000001000ull; /* wrong hi != 0x10 */
    binds.vs.vertex_buffers_va = 0x0000001000002000ull;
    binds.vs.push_data = (const uint8_t *)pc_words;
    binds.vs.push_data_size = sizeof(pc_words);
    binds.ps.set_valid_mask = 1u;
    binds.ps.set_vas[0] = 0x0000001000003000ull;
    binds.ps.push_const_va = 0x0000001000004000ull;
    CHECK(gm_pm4_gfx3d_set_bindings(&enc, &binds, &reason) == GM_PM4_FALLBACK_RADV &&
          reason == GM_PM4_FB_VA_OUTSIDE_ADDR32_HI,
          "reject VA outside address32_hi");

    /* Fix VA and bind all dynamic state */
    binds.vs.set_vas[0] = 0x0000001000001000ull;
    CHECK(gm_pm4_gfx3d_set_bindings(&enc, &binds, &reason) == GM_PM4_OK, "valid bindings");

    gm_pm4_gfx3d_viewport_t vp = gm_pm4_gfx3d_viewport_from_metal(0.0, 0.0, 1920.0, 1080.0, 0.0, 1.0, false);
    gm_pm4_gfx3d_scissor_t sc = { 10, 20, 800, 600 };
    float blend_c[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    CHECK(gm_pm4_gfx3d_set_viewport(&enc, &vp) == GM_PM4_OK, "set_viewport");
    CHECK(gm_pm4_gfx3d_set_scissor(&enc, &sc) == GM_PM4_OK, "set_scissor");
    CHECK(gm_pm4_gfx3d_set_cull_and_front_face(&enc, GM_PM4_GFX3D_CULL_BACK, GM_PM4_GFX3D_FRONT_CW, false) == GM_PM4_OK,
          "set_cull");
    CHECK(gm_pm4_gfx3d_set_stencil_ref_masks(&enc, 0x5Au, 0xA5u, 0xFFu, 0xF0u, 0x0Fu, 0xCCu) == GM_PM4_OK,
          "set_stencil_ref_masks");
    CHECK(gm_pm4_gfx3d_set_blend_constants(&enc, blend_c) == GM_PM4_OK, "set_blend_constants");

    /* Draw 1: emits full dirty state + NUM_INSTANCES + DRAW_INDEX_AUTO */
    CHECK(gm_pm4_gfx3d_draw(&enc, 36u, 2u, 0u, 0u, &reason) == GM_PM4_OK, "draw 1");
    const uint32_t after_draw1 = enc.len_dw;

    /* Redundantly re-bind EVERY single state with identical values before Draw 2! */
    CHECK(gm_pm4_gfx3d_set_pso(&enc, &pso, &reason) == GM_PM4_OK, "redundant set_pso");
    CHECK(gm_pm4_gfx3d_set_viewport(&enc, &vp) == GM_PM4_OK, "redundant set_viewport");
    CHECK(gm_pm4_gfx3d_set_scissor(&enc, &sc) == GM_PM4_OK, "redundant set_scissor");
    CHECK(gm_pm4_gfx3d_set_cull_and_front_face(&enc, GM_PM4_GFX3D_CULL_BACK, GM_PM4_GFX3D_FRONT_CW, false) == GM_PM4_OK,
          "redundant set_cull");
    CHECK(gm_pm4_gfx3d_set_stencil_ref_masks(&enc, 0x5Au, 0xA5u, 0xFFu, 0xF0u, 0x0Fu, 0xCCu) == GM_PM4_OK,
          "redundant set_stencil");
    CHECK(gm_pm4_gfx3d_set_blend_constants(&enc, blend_c) == GM_PM4_OK, "redundant set_blend");
    CHECK(gm_pm4_gfx3d_set_primitive_topology(&enc, GM_PM4_GFX3D_TOPO_TRIANGLE_LIST, &reason) == GM_PM4_OK,
          "redundant set_topology");
    CHECK(gm_pm4_gfx3d_set_bindings(&enc, &binds, &reason) == GM_PM4_OK, "redundant set_bindings");

    /* Draw 2: exact 3 dwords (ONLY PKT3_DRAW_INDEX_AUTO, zero duplicate state packets!) */
    CHECK(gm_pm4_gfx3d_draw(&enc, 36u, 2u, 0u, 0u, &reason) == GM_PM4_OK, "draw 2");
    CHECK(enc.len_dw - after_draw1 == 3u, "redundant draw emits ONLY 3-dword DRAW_INDEX_AUTO");
    CHECK(enc.pso_elisions == 1u, "pso elided");
    CHECK(enc.viewport_elisions == 1u, "viewport elided");
    CHECK(enc.scissor_elisions == 1u, "scissor elided");
    CHECK(enc.raster_elisions == 1u, "raster elided");
    CHECK(enc.depth_stencil_elisions == 1u, "depth/stencil ctrl elided");
    CHECK(enc.stencil_elisions == 1u, "stencil ref/masks elided");
    CHECK(enc.blend_const_elisions == 1u, "blend constants elided");
    CHECK(enc.topology_elisions == 1u, "topology elided");
    CHECK(enc.num_instances_elisions == 1u, "NUM_INSTANCES elided");
    CHECK(enc.binding_sgpr_elisions == 10u, "all 8 VS + 2 PS SGPRs elided");

    /* Draw 3: change ONLY 1 inline push constant word -> emits 1 single-dword SH write + 3-dw draw = 6 dw */
    const uint32_t after_draw2 = enc.len_dw;
    pc_words[1] = 0x99998888u;
    CHECK(gm_pm4_gfx3d_set_bindings(&enc, &binds, &reason) == GM_PM4_OK, "update 1 push constant");
    CHECK(gm_pm4_gfx3d_draw(&enc, 36u, 2u, 0u, 0u, &reason) == GM_PM4_OK, "draw 3");
    CHECK(enc.len_dw - after_draw2 == 6u, "single changed SGPR emits 3-dw SET_SH_REG + 3-dw draw");
    CHECK(enc.binding_sgpr_elisions == 19u, "9 of 10 SGPRs elided on draw 3");

    /* End pass with 64-bit timeline fence */
    gm_pm4_gfx3d_build_result_t res;
    CHECK(gm_pm4_gfx3d_end_pass(&enc, true, 0x0000001009000000ull, 0x123456789ABCDEF0ull, true, &res) == GM_PM4_OK,
          "end_pass ok");
    CHECK((res.len_dw & 7u) == 0u, "IB padded to 8-dword boundary");
    CHECK(res.draws_emitted == 3u && res.emitted_clear_state && res.emitted_radv_handoff_barrier &&
          res.needs_radv_full_state_reemit && res.hw_ip_type == RDNA4N_HW_IP_GFX,
          "result metadata verified");

    pm4_scan_t scan;
    CHECK(scan_pm4_ib(enc.buf, res.len_dw, &scan), "PM4 packet stream well-formed");
    CHECK(scan.context_control_count == 1u, "1 CONTEXT_CONTROL");
    CHECK(scan.clear_state_count == 2u, "2 CLEAR_STATE (begin + handoff)");
    CHECK(scan.draw_auto_count == 3u, "3 DRAW_INDEX_AUTO");
    CHECK(scan.num_instances_count == 1u && scan.last_num_instances == 2u, "1 NUM_INSTANCES=2");
    CHECK(scan.vgt_prim_type_writes == 1u && scan.last_vgt_prim_type == GM_VGT_PT_TRILIST,
          "VGT_PRIMITIVE_TYPE emitted once");
    CHECK(scan.vgt_flush_count == 1u && scan.ps_partial_flush_count == 1u &&
          scan.db_flush_count == 1u && scan.cb_flush_count == 1u &&
          scan.acquire_mem_count == 1u && scan.last_acquire_gcr == GM_GCR_CNTL_DEVICE_FULL &&
          scan.pfp_sync_me_count == 1u && scan.release_mem_count == 1u,
          "full CB/DB/GL2 handoff barrier + timeline RELEASE_MEM verified");

    /* Verify exact GFX12 register values decoded from stream */
    const uint32_t off_cb0_fdcc = gm_gfx12_ctx_reg_off(GM_R_028C70_CB_COLOR0_FDCC_CONTROL);
    const uint32_t off_cb1_fdcc = gm_gfx12_ctx_reg_off(GM_R_028C70_CB_COLOR0_FDCC_CONTROL + GM_GFX12_CB_COLOR_STRIDE);
    const uint32_t off_cb2_info = gm_gfx12_ctx_reg_off(GM_R_028EC0_CB_COLOR0_INFO + 2u * GM_GFX12_CB_COLOR_INFO_STRIDE);
    const uint32_t off_hiz_info = gm_gfx12_ctx_reg_off(GM_R_028B94_PA_SC_HIZ_INFO);
    const uint32_t off_vp_xsc   = gm_gfx12_ctx_reg_off(GM_R_02843C_PA_CL_VPORT_XSCALE);
    const uint32_t off_sc_tl    = gm_gfx12_ctx_reg_off(GM_R_028240_PA_SC_GENERIC_SCISSOR_TL);
    const uint32_t off_sc_br    = gm_gfx12_ctx_reg_off(GM_R_028244_PA_SC_GENERIC_SCISSOR_BR);
    const uint32_t off_win_br   = gm_gfx12_ctx_reg_off(GM_R_028208_PA_SC_WINDOW_SCISSOR_BR);
    const uint32_t off_st_ref   = gm_gfx12_ctx_reg_off(GM_R_028088_DB_STENCIL_REF);
    const uint32_t off_st_wmask = gm_gfx12_ctx_reg_off(GM_R_028094_DB_STENCIL_WRITE_MASK);
    const uint32_t off_su_sc    = gm_gfx12_ctx_reg_off(GM_R_02881C_PA_SU_SC_MODE_CNTL);
    const uint32_t off_vs_lo    = gm_gfx12_sh_reg_off(GM_R_00B224_SPI_SHADER_PGM_LO_ES);
    const uint32_t off_vs_hi    = gm_gfx12_sh_reg_off(GM_R_00B218_SPI_SHADER_PGM_HI_ES);
    const uint32_t off_ps_lo    = gm_gfx12_sh_reg_off(GM_R_00B020_SPI_SHADER_PGM_LO_PS);

    CHECK(scan.seen_ctx[off_cb0_fdcc] && scan.last_ctx_vals[off_cb0_fdcc] == 0x00000015u,
          "CB0 FDCC control emitted");
    CHECK(scan.seen_ctx[off_cb1_fdcc] && scan.last_ctx_vals[off_cb1_fdcc] == GM_CB_FDCC_FRAGMENT_COMPRESS_DISABLE,
          "CB1 FDCC disabled emitted");
    CHECK(scan.seen_ctx[off_cb2_info] && scan.last_ctx_vals[off_cb2_info] == 0u,
          "unused CB2 disabled");
    CHECK(scan.seen_ctx[off_hiz_info] && scan.last_ctx_vals[off_hiz_info] == 1u,
          "GFX12 HiZ info emitted");
    CHECK(scan.last_ctx_vals[off_vp_xsc] == f32_bits(960.0f) &&
          scan.last_ctx_vals[off_vp_xsc + 1u] == f32_bits(960.0f) &&
          scan.last_ctx_vals[off_vp_xsc + 2u] == f32_bits(-540.0f) &&
          scan.last_ctx_vals[off_vp_xsc + 3u] == f32_bits(540.0f),
          "Metal Y-flipped 8-dw GFX12 viewport exact");
    CHECK(scan.last_ctx_vals[off_sc_tl] == (10u | (20u << 16)) &&
          scan.last_ctx_vals[off_sc_br] == (809u | (619u << 16)),
          "GFX12 inclusive generic scissor BR = max - 1");
    CHECK(scan.last_ctx_vals[off_win_br] == (1919u | (1079u << 16)),
          "GFX12 inclusive window scissor BR = render_wh - 1");
    CHECK(scan.last_ctx_vals[off_st_ref] == (0x5Au | (0xA5u << 8)) &&
          scan.last_ctx_vals[off_st_wmask] == (0x0Fu | (0xCCu << 8)),
          "GFX12 stencil ref & masks exact");
    CHECK(scan.last_ctx_vals[off_su_sc] == (GM_PA_SU_SC_CULL_BACK | GM_PA_SU_SC_FACE_CW),
          "PA_SU_SC_MODE_CNTL cull+CW exact");
    CHECK(scan.seen_sh[off_vs_lo] && scan.last_sh_vals[off_vs_lo] == (uint32_t)(pso.vs_code_va >> 8) &&
          scan.seen_sh[off_vs_hi] && scan.last_sh_vals[off_vs_hi] == (uint32_t)((pso.vs_code_va >> 40) & 0xFFu) &&
          scan.seen_sh[off_ps_lo] && scan.last_sh_vals[off_ps_lo] == (uint32_t)(pso.ps_code_va >> 8),
          "GFX12 NGG-VS (LO_ES/HI_ES) and PS code VAs exact");

    /* Verify submit framing */
    gm_pm4_gfx3d_submit_frame_t frame;
    CHECK(gm_pm4_gfx3d_frame_submit(&res, 7u, 0x000000100A000000ull, true, 42u, 16u, &frame) == GM_PM4_OK,
          "frame_submit valid");
    CHECK(frame.hdr.abi == RDNA4N_ABI_VERSION && frame.hdr.ctx_id == 7u &&
          frame.hdr.flags == RDNA4N_CS_HAS_FENCE && frame.hdr.fence_handle == 42u &&
          frame.ib.ip_type == RDNA4N_HW_IP_GFX && frame.ib.ib_bytes == res.len_dw * 4u,
          "submit frame wire fields exact");
    CHECK(gm_pm4_gfx3d_frame_submit(&res, 0u, 0x000000100A000000ull, false, 0u, 0u, &frame) == GM_PM4_ERR_INVALID_ARG,
          "frame_submit rejects ctx_id=0");

    gm_pm4_gfx3d_encoder_destroy(&enc);
}

/* ---- 3. Indexed, instanced, indirect, indexed-indirect, HiZ WA, and mid-CB handoff ---- */
static void test_indexed_indirect_hiz_wa_and_handoff(void) {
    radv_darwin_surface_desc_v1 col0 = make_color_surface(GM_PM4_GC_12_0_1_NAVI48,
                                                          0x0000001011000000ull, 1280u, 720u, true);
    radv_darwin_surface_desc_v1 ds = make_ds_surface(GM_PM4_GC_12_0_1_NAVI48,
                                                     0x0000001012000000ull, 0x0000001013000000ull,
                                                     0x0000001014000000ull, 1280u, 720u,
                                                     true /* GFX12 HiZ partial WA */);
    gm_pm4_gfx3d_pass_desc_t pass = make_valid_pass(&col0, &ds);
    pass.gc_version = GM_PM4_GC_12_0_1_NAVI48;
    pass.render_width = 1280u;
    pass.render_height = 720u;

    radv_darwin_gfx3d_pso_v1 pso = make_valid_pso(GM_PM4_GC_12_0_1_NAVI48, 1u, false);

    gm_pm4_gfx3d_encoder_t enc;
    CHECK(gm_pm4_gfx3d_encoder_init_growable(&enc, GM_PM4_GC_12_0_1_NAVI48, 64u, 4096u) == GM_PM4_OK,
          "navi48 growable init");
    gm_pm4_fallback_reason_t reason = GM_PM4_FB_NONE;
    CHECK(gm_pm4_gfx3d_begin_pass(&enc, &pass, &reason) == GM_PM4_OK, "begin_pass navi48");
    CHECK(gm_pm4_gfx3d_set_pso(&enc, &pso, &reason) == GM_PM4_OK, "set_pso navi48");

    /* Patch list rejected fail-closed */
    CHECK(gm_pm4_gfx3d_set_primitive_topology(&enc, GM_PM4_GFX3D_TOPO_PATCH_LIST, &reason) == GM_PM4_FALLBACK_RADV &&
          reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE,
          "PATCH_LIST rejected");
    CHECK(gm_pm4_gfx3d_set_primitive_topology(&enc, GM_PM4_GFX3D_TOPO_TRIANGLE_STRIP, &reason) == GM_PM4_OK,
          "TRIANGLE_STRIP accepted");

    /* Empty scissor encoding check */
    gm_pm4_gfx3d_scissor_t empty_sc = { 0, 0, 0, 0 };
    CHECK(gm_pm4_gfx3d_set_scissor(&enc, &empty_sc) == GM_PM4_OK, "empty scissor ok");

    /* 1. Two 32-bit indexed draws: second must elide VGT_INDEX_TYPE & NUM_INSTANCES */
    CHECK(gm_pm4_gfx3d_draw_indexed(&enc, 0x0000001020000000ull, 1024u, GM_PM4_GFX3D_INDEX_UINT32,
                                    300u, 4u, -12, 1u, &reason) == GM_PM4_OK, "indexed draw 1");
    CHECK(gm_pm4_gfx3d_draw_indexed(&enc, 0x0000001020000400ull, 512u, GM_PM4_GFX3D_INDEX_UINT32,
                                    120u, 4u, -12, 1u, &reason) == GM_PM4_OK, "indexed draw 2");
    CHECK(enc.index_type_elisions == 1u && enc.num_instances_elisions == 1u,
          "indexed draw 2 elides VGT_INDEX_TYPE and NUM_INSTANCES");

    /* 2. Non-indexed draw clobbers VGT_INDEX_TYPE -> subsequent 32-bit indexed draw must re-emit it */
    CHECK(gm_pm4_gfx3d_draw(&enc, 6u, 4u, 0u, 0u, &reason) == GM_PM4_OK, "non-indexed draw");
    CHECK(gm_pm4_gfx3d_draw_indexed(&enc, 0x0000001020000800ull, 256u, GM_PM4_GFX3D_INDEX_UINT32,
                                    60u, 4u, 0, 0u, &reason) == GM_PM4_OK, "indexed draw 3");

    /* 3. Indirect multi-draw + indexed indirect multi-draw with count buffer */
    CHECK(gm_pm4_gfx3d_draw_indirect(&enc, 0x0000001030000000ull, 8u, 16u,
                                     0x0000001030001000ull, &reason) == GM_PM4_OK, "draw_indirect_multi");
    CHECK(gm_pm4_gfx3d_draw_indexed_indirect(&enc, 0x0000001020001000ull, 4096u,
                                             GM_PM4_GFX3D_INDEX_UINT16,
                                             0x0000001030002000ull, 4u, 20u,
                                             0ull, &reason) == GM_PM4_OK, "draw_index_indirect_multi");

    /* 4. Mid-CB PM4 -> RADV handoff barrier resets hardware shadow state cleanly */
    CHECK(gm_pm4_gfx3d_emit_radv_handoff_barrier(&enc) == GM_PM4_OK, "mid-CB handoff barrier");
    CHECK(!enc.hw_pso_valid && !enc.hw_viewport_valid && !enc.hw_scissor_valid &&
          !enc.hw_index_type_valid && !enc.hw_num_instances_valid,
          "handoff barrier resets all hw shadow state");

    /* Another draw after handoff barrier re-emits state cleanly */
    CHECK(gm_pm4_gfx3d_draw(&enc, 3u, 1u, 0u, 0u, &reason) == GM_PM4_OK, "post-handoff draw");

    gm_pm4_gfx3d_build_result_t res;
    CHECK(gm_pm4_gfx3d_end_pass(&enc, false, 0ull, 0ull, false, &res) == GM_PM4_OK, "end_pass navi48");
    CHECK(res.draws_emitted == 7u && res.indexed_draws_emitted == 4u &&
          res.indirect_draws_emitted == 2u && res.emitted_hiz_wa_bop,
          "draw counts & HiZ WA flag exact");

    pm4_scan_t scan;
    CHECK(scan_pm4_ib(enc.buf, res.len_dw, &scan), "navi48 IB stream valid");
    CHECK(scan.draw_index_2_count == 3u, "3 DRAW_INDEX_2");
    CHECK(scan.draw_auto_count == 2u, "2 DRAW_INDEX_AUTO");
    CHECK(scan.draw_indirect_multi_count == 1u, "1 DRAW_INDIRECT_MULTI");
    CHECK(scan.draw_index_indirect_multi_count == 1u, "1 DRAW_INDEX_INDIRECT_MULTI");
    CHECK(scan.set_base_count == 2u && scan.index_base_count == 1u && scan.index_buf_size_count == 1u,
          "SET_BASE / INDEX_BASE / INDEX_BUFFER_SIZE counts exact");
    CHECK(scan.vgt_index_type_writes == 3u && scan.last_vgt_index_type == GM_VGT_INDEX_16,
          "VGT_INDEX_TYPE emitted 3x (32b, re-emitted 32b after auto, 16b indexed-indirect)");
    CHECK(scan.release_mem_bop_count == 7u, "7 GFX12 HiZ partial WA BOP RELEASE_MEM packets");
    CHECK(scan.vgt_flush_count == 2u && scan.acquire_mem_count == 2u && scan.clear_state_count == 3u,
          "2 handoff barriers (mid-CB + end_pass) and 3 CLEAR_STATE");

    const uint32_t off_sc_tl = gm_gfx12_ctx_reg_off(GM_R_028250_PA_SC_VPORT_SCISSOR_0_TL);
    const uint32_t off_sc_br = gm_gfx12_ctx_reg_off(GM_R_028254_PA_SC_VPORT_SCISSOR_0_BR);
    CHECK(scan.last_ctx_vals[off_sc_tl] == (1u | (1u << 16)) && scan.last_ctx_vals[off_sc_br] == 0u,
          "empty scissor encoded as GFX12 TL=(1,1) BR=(0,0)");

    gm_pm4_gfx3d_encoder_destroy(&enc);

    /* Reject indirect draw when PSO has no vs_base_vertex_start_instance SGPR */
    {
        uint32_t ib[512];
        gm_pm4_gfx3d_encoder_t e2;
        radv_darwin_gfx3d_pso_v1 pno = make_valid_pso(GM_PM4_GC_12_0_1_NAVI48, 1u, false);
        pno.flags &= ~(RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE | RADV_DARWIN_GFX3D_F_USES_DRAW_ID);
        pno.vs_sgprs.vs_base_vertex_start_instance = (radv_darwin_user_sgpr_loc_v1){ -1, 0 };
        pno.vs_sgprs.ngg_lds_layout = (radv_darwin_user_sgpr_loc_v1){ 0, 1 };
        pno.vs_num_user_sgprs = 1u;
        pno.vs_rsrc2 = encode_gfx12_rsrc2(1u, false);

        CHECK(gm_pm4_gfx3d_encoder_init_fixed(&e2, GM_PM4_GC_12_0_1_NAVI48, ib, 512u) == GM_PM4_OK, "e2 init");
        CHECK(gm_pm4_gfx3d_begin_pass(&e2, &pass, &reason) == GM_PM4_OK, "e2 begin");
        CHECK(gm_pm4_gfx3d_set_pso(&e2, &pno, &reason) == GM_PM4_OK, "e2 pso");
        CHECK(gm_pm4_gfx3d_set_primitive_topology(&e2, GM_PM4_GFX3D_TOPO_TRIANGLE_LIST, &reason) == GM_PM4_OK, "e2 topo");
        CHECK(gm_pm4_gfx3d_draw_indirect(&e2, 0x0000001030000000ull, 1u, 16u, 0ull, &reason) == GM_PM4_FALLBACK_RADV &&
              reason == GM_PM4_FB_GFX3D_UNSUPPORTED_STATE,
              "indirect draw without vtx_base_sgpr fails closed");
    }

    /* Atomic fixed-IB overflow check */
    {
        uint32_t tiny[32];
        gm_pm4_gfx3d_encoder_t e3;
        CHECK(gm_pm4_gfx3d_encoder_init_fixed(&e3, GM_PM4_GC_12_0_1_NAVI48, tiny, 32u) == GM_PM4_OK, "tiny init");
        CHECK(gm_pm4_gfx3d_begin_pass(&e3, &pass, &reason) == GM_PM4_ERR_IB_OVERFLOW &&
              e3.len_dw == 0u && e3.overflowed,
              "fixed IB overflow is atomic (0 dwords written)");
    }
}

/* ---- 4. Synthetic GFX12 graphics ELF64 (.text + .AMDGPU.config) cache test ---- */
static size_t build_synthetic_gfx_elf(uint8_t *out, size_t cap, uint32_t elf_mach,
                                      gm_pm4_shader_stage_t stage,
                                      uint32_t rsrc1, uint32_t rsrc2, uint32_t rsrc4) {
    /* Minimal 64-bit little-endian ELF with 4 sections: NULL, .shstrtab, .text, .AMDGPU.config */
    static const char shstr[] = "\0.shstrtab\0.text\0.AMDGPU.config\0";
    const uint32_t text_code[4] = { 0xBF800000u, 0xBF800000u, GM_GFX12_ISA_S_ENDPGM, GM_GFX12_ISA_S_CODE_END };
    const uint32_t r1_addr = (stage == GM_PM4_STAGE_VS) ? GM_R_00B228_SPI_SHADER_PGM_RSRC1_GS : GM_R_00B028_SPI_SHADER_PGM_RSRC1_PS;
    const uint32_t r2_addr = (stage == GM_PM4_STAGE_VS) ? GM_R_00B22C_SPI_SHADER_PGM_RSRC2_GS : GM_R_00B02C_SPI_SHADER_PGM_RSRC2_PS;
    const uint32_t r4_addr = (stage == GM_PM4_STAGE_VS) ? GM_R_00B220_SPI_SHADER_PGM_RSRC4_GS : GM_R_00B01C_SPI_SHADER_PGM_RSRC4_PS;
    const uint32_t cfg_pairs[6] = { r1_addr, rsrc1, r2_addr, rsrc2, r4_addr, rsrc4 };

    const uint64_t shstr_off = 64u;
    const uint64_t text_off  = 128u;
    const uint64_t cfg_off   = 160u;
    const uint64_t shdr_off  = 208u;
    const size_t total = (size_t)(shdr_off + 4u * 64u);
    if (total > cap) return 0u;
    memset(out, 0, total);

    /* ELF64 header */
    out[0] = 0x7Fu; out[1] = 'E'; out[2] = 'L'; out[3] = 'F';
    out[4] = 2u; out[5] = 1u; out[6] = 1u;
    uint16_t e_machine = GM_PM4_ELF_MACHINE_AMDGPU;
    uint32_t e_flags = elf_mach;
    uint16_t e_shentsize = 64u, e_shnum = 4u, e_shstrndx = 1u;
    memcpy(out + 18u, &e_machine, 2u);
    memcpy(out + 40u, &shdr_off, 8u);
    memcpy(out + 48u, &e_flags, 4u);
    memcpy(out + 58u, &e_shentsize, 2u);
    memcpy(out + 60u, &e_shnum, 2u);
    memcpy(out + 62u, &e_shstrndx, 2u);

    memcpy(out + shstr_off, shstr, sizeof(shstr));
    memcpy(out + text_off, text_code, sizeof(text_code));
    memcpy(out + cfg_off, cfg_pairs, sizeof(cfg_pairs));

    /* Section headers (64 bytes each): [1]=.shstrtab, [2]=.text, [3]=.AMDGPU.config */
    uint8_t *sh1 = out + shdr_off + 64u;
    uint32_t n1 = 1u, t1 = 3u;
    uint64_t sz1 = sizeof(shstr);
    memcpy(sh1 + 0u, &n1, 4u); memcpy(sh1 + 4u, &t1, 4u);
    memcpy(sh1 + 24u, &shstr_off, 8u); memcpy(sh1 + 32u, &sz1, 8u);

    uint8_t *sh2 = out + shdr_off + 128u;
    uint32_t n2 = 11u, t2 = 1u;
    uint64_t sz2 = sizeof(text_code);
    memcpy(sh2 + 0u, &n2, 4u); memcpy(sh2 + 4u, &t2, 4u);
    memcpy(sh2 + 24u, &text_off, 8u); memcpy(sh2 + 32u, &sz2, 8u);

    uint8_t *sh3 = out + shdr_off + 192u;
    uint32_t n3 = 17u, t3 = 1u;
    uint64_t sz3 = sizeof(cfg_pairs);
    memcpy(sh3 + 0u, &n3, 4u); memcpy(sh3 + 4u, &t3, 4u);
    memcpy(sh3 + 24u, &cfg_off, 8u); memcpy(sh3 + 32u, &sz3, 8u);

    return total;
}

static void test_graphics_elf_shader_cache(void) {
    uint8_t heap[16384];
    char tmp_dir[] = "/tmp/gm_pm4_gfx3d_cache_XXXXXX";
    char *dir = mkdtemp(tmp_dir);
    CHECK(dir != NULL, "mkdtemp ok");
    if (!dir) return;

    gm_pm4_shader_cache_t cache;
    CHECK(gm_pm4_shader_cache_init(&cache, GM_PM4_GC_12_0_0_NAVI44,
                                   0x0000001050000000ull, heap, sizeof(heap), 16u, dir) == GM_PM4_OK,
          "shader cache init");

    uint8_t vs_elf[1024], ps_elf[1024], bad_gc_elf[1024], scratch_elf[1024];
    const uint32_t vs_r2 = encode_gfx12_rsrc2(20u, false);
    const uint32_t ps_r2 = encode_gfx12_rsrc2(32u, false); /* exercises GFX12 bit 27 MSB */
    size_t vs_len = build_synthetic_gfx_elf(vs_elf, sizeof(vs_elf), GM_PM4_EF_AMDGPU_MACH_GFX1200,
                                            GM_PM4_STAGE_VS, 0x002C0041u, vs_r2, 0x00000004u);
    size_t ps_len = build_synthetic_gfx_elf(ps_elf, sizeof(ps_elf), GM_PM4_EF_AMDGPU_MACH_GFX1200,
                                            GM_PM4_STAGE_PS, 0x002C0042u, ps_r2, 0x00000008u);
    size_t bad_gc_len = build_synthetic_gfx_elf(bad_gc_elf, sizeof(bad_gc_elf), GM_PM4_EF_AMDGPU_MACH_GFX1201,
                                                GM_PM4_STAGE_VS, 0x002C0041u, vs_r2, 0u);
    size_t scratch_len = build_synthetic_gfx_elf(scratch_elf, sizeof(scratch_elf), GM_PM4_EF_AMDGPU_MACH_GFX1200,
                                                 GM_PM4_STAGE_VS, 0x002C0041u, encode_gfx12_rsrc2(4u, true), 0u);
    CHECK(vs_len > 0u && ps_len > 0u, "built synthetic gfx ELFs");

    uint8_t pkey[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("test.gfx3d.pso.v1", 17u, pkey);

    /* Reject cross-GC ELF and scratch ELF fail-closed */
    const gm_pm4_shader_entry_t *e_bad = NULL;
    CHECK(gm_pm4_shader_cache_ingest_gfx_elf(&cache, pkey, GM_PM4_STAGE_VS,
                                             bad_gc_elf, bad_gc_len, NULL, &e_bad) == GM_PM4_ERR_CORRUPT,
          "reject GFX1201 ELF in GFX1200 cache");
    CHECK(gm_pm4_shader_cache_ingest_gfx_elf(&cache, pkey, GM_PM4_STAGE_VS,
                                             scratch_elf, scratch_len, NULL, &e_bad) == GM_PM4_FALLBACK_RADV,
          "reject scratch VS ELF");

    /* Ingest valid VS+PS pair */
    const gm_pm4_shader_entry_t *vs_ent = NULL, *ps_ent = NULL;
    CHECK(gm_pm4_shader_cache_ingest_gfx_pair(&cache, pkey,
                                              vs_elf, vs_len, NULL,
                                              ps_elf, ps_len, NULL,
                                              &vs_ent, &ps_ent) == GM_PM4_OK &&
          vs_ent != NULL && ps_ent != NULL,
          "ingest VS+PS pair ok");
    CHECK(vs_ent->meta.stage == GM_PM4_STAGE_VS && vs_ent->meta.user_sgpr_count == 20u &&
          vs_ent->meta.rsrc2 == vs_r2 && vs_ent->meta.rsrc3 == 0x00000004u,
          "VS .AMDGPU.config metadata parsed");
    CHECK(ps_ent->meta.stage == GM_PM4_STAGE_PS && ps_ent->meta.user_sgpr_count == 32u &&
          ps_ent->meta.rsrc2 == ps_r2 && ps_ent->meta.rsrc3 == 0x00000008u,
          "PS .AMDGPU.config metadata parsed (USER_SGPR_MSB=32)");
    gm_pm4_shader_cache_destroy(&cache);

    /* Cold cache reloads VS+PS pair from persistent disk cache */
    gm_pm4_shader_cache_t cold;
    CHECK(gm_pm4_shader_cache_init(&cold, GM_PM4_GC_12_0_0_NAVI44,
                                   0x0000001060000000ull, heap, sizeof(heap), 16u, dir) == GM_PM4_OK,
          "cold cache init");
    const gm_pm4_shader_entry_t *vs2 = NULL, *ps2 = NULL;
    CHECK(gm_pm4_shader_cache_lookup_gfx_pair(&cold, pkey, &vs2, &ps2) &&
          vs2 != NULL && ps2 != NULL && cold.disk_hits == 2u &&
          vs2->meta.user_sgpr_count == 20u && ps2->meta.user_sgpr_count == 32u,
          "cold cache disk reload for VS+PS pair");
    gm_pm4_shader_cache_destroy(&cold);

    /* Clean up temp disk files */
    uint8_t vs_key[GM_PM4_SHA256_BYTES], ps_key[GM_PM4_SHA256_BYTES];
    char hex[GM_PM4_SHA256_HEX_LEN + 1], path[512];
    gm_pm4_shader_cache_derive_stage_key(pkey, GM_PM4_STAGE_VS, vs_key);
    gm_pm4_shader_cache_derive_stage_key(pkey, GM_PM4_STAGE_PS, ps_key);
    gm_pm4_sha256_hex(vs_key, hex);
    snprintf(path, sizeof(path), "%s/%s.pm4bin", dir, hex);
    (void)unlink(path);
    gm_pm4_sha256_hex(ps_key, hex);
    snprintf(path, sizeof(path), "%s/%s.pm4bin", dir, hex);
    (void)unlink(path);
    (void)rmdir(dir);
}

int main(void) {
    test_runtime_and_eligibility_matrix();
    test_dirty_state_elision_and_registers();
    test_indexed_indirect_hiz_wa_and_handoff();
    test_graphics_elf_shader_cache();

    if (g_failures != 0) {
        fprintf(stderr, "test_pm4_gfx3d: FAILED (%d/%d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("test_pm4_gfx3d: PASS (%d checks, 0 failures)\n", g_checks);
    return 0;
}
