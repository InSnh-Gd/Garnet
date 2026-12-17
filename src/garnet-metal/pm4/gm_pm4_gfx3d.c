/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_gfx3d.c - Tier-3 Common 3D (VS+FS) Direct GFX12 PM4 Fast-Path IB Builder.
 */
#include "gm_pm4_gfx3d.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool gfx3d_str_eq_nocase(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool va_is_canonical_48(uint64_t va) {
    uint64_t hi = va >> 47;
    return hi == 0ull || hi == 0x1FFFFull;
}

static bool shifted256_va_valid(uint64_t base_shr8) {
    if (base_shr8 == 0ull || (base_shr8 >> 56) != 0ull) return false;
    return va_is_canonical_48(base_shr8 << 8);
}

static bool va_matches_addr32_hi(uint64_t va, uint32_t address32_hi) {
    if (va == 0ull || !va_is_canonical_48(va)) return false;
    return (uint32_t)(va >> 32) == address32_hi;
}

static uint32_t popcount64(uint64_t v) {
    uint32_t n = 0u;
    while (v != 0ull) {
        v &= (v - 1ull);
        ++n;
    }
    return n;
}

static uint32_t f32_to_u32(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

/* GFX12 SPI_SHADER_PGM_RSRC2_{GS,PS}: USER_SGPR=[1:5], USER_SGPR_MSB=[27:27]. */
static uint32_t gfx12_rsrc2_user_sgprs(uint32_t rsrc2) {
    return ((rsrc2 >> 1) & 0x1Fu) | (((rsrc2 >> 27) & 0x1u) << 5);
}

static bool loc_valid(radv_darwin_user_sgpr_loc_v1 loc, uint32_t max_sgprs) {
    if (loc.sgpr_idx < 0) return loc.sgpr_idx == -1 && loc.num_sgprs == 0u;
    if (loc.num_sgprs == 0u) return false;
    return (uint32_t)loc.sgpr_idx + (uint32_t)loc.num_sgprs <= max_sgprs;
}

static uint32_t loc_end(radv_darwin_user_sgpr_loc_v1 loc) {
    if (loc.sgpr_idx < 0 || loc.num_sgprs == 0u) return 0u;
    return (uint32_t)loc.sgpr_idx + (uint32_t)loc.num_sgprs;
}

bool gm_pm4_gfx3d_runtime_enabled(const char *global_env_override,
                                  const char *gfx3d_env_override,
                                  gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!gm_pm4_runtime_enabled(global_env_override)) {
        if (out_reason) *out_reason = GM_PM4_FB_KILL_SWITCH;
        return false;
    }
    const char *val = gfx3d_env_override ? gfx3d_env_override : getenv("GARNET_NATIVE_PM4_GFX3D");
    if (!val || val[0] == '\0') {
        return true; /* Enabled by default whenever GARNET_NATIVE_PM4 is active */
    }
    if (strcmp(val, "0") == 0 ||
        gfx3d_str_eq_nocase(val, "false") ||
        gfx3d_str_eq_nocase(val, "off") ||
        gfx3d_str_eq_nocase(val, "no")) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_KILL_SWITCH;
        return false;
    }
    if (strcmp(val, "1") == 0 ||
        gfx3d_str_eq_nocase(val, "true") ||
        gfx3d_str_eq_nocase(val, "on") ||
        gfx3d_str_eq_nocase(val, "yes")) {
        return true;
    }
    if (out_reason) *out_reason = GM_PM4_FB_GFX3D_KILL_SWITCH;
    return false;
}

/* ---- Fail-closed validation of RADV-exported surface & PSO templates ---- */

gm_pm4_status_t gm_pm4_gfx3d_validate_surface(const radv_darwin_surface_desc_v1 *surf,
                                              uint32_t expected_gc_version,
                                              uint32_t expected_kind,
                                              gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!surf) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (!gm_pm4_gc_is_gfx12(expected_gc_version)) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }
    if (surf->abi_version != RADV_DARWIN_SURFACE_PM4_ABI_V1 ||
        surf->struct_size != sizeof(*surf) ||
        surf->reserved0 != 0u || surf->reserved_cb != 0u || surf->reserved_ds != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (surf->reserved[i] != 0ull) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
            return GM_PM4_FALLBACK_RADV;
        }
    }
    if (surf->gc_version != expected_gc_version) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }
    if (surf->kind != expected_kind) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (surf->width == 0u || surf->height == 0u ||
        surf->width > 16384u || surf->height > 16384u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (surf->samples != 1u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (surf->layer_count != 1u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }

    if (expected_kind == RADV_DARWIN_SURFACE_COLOR) {
        if (!shifted256_va_valid(surf->cb_color_base)) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
            return GM_PM4_FALLBACK_RADV;
        }
        if ((surf->flags & (RADV_DARWIN_SURF_F_HAS_HIZ |
                            RADV_DARWIN_SURF_F_HAS_DEPTH |
                            RADV_DARWIN_SURF_F_HAS_STENCIL)) != 0u) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
            return GM_PM4_FALLBACK_RADV;
        }
        return GM_PM4_OK;
    }
    if (expected_kind == RADV_DARWIN_SURFACE_DEPTH_STENCIL) {
        const bool has_d = (surf->flags & RADV_DARWIN_SURF_F_HAS_DEPTH) != 0u;
        const bool has_s = (surf->flags & RADV_DARWIN_SURF_F_HAS_STENCIL) != 0u;
        if (!has_d && !has_s) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
            return GM_PM4_FALLBACK_RADV;
        }
        if (has_d && !shifted256_va_valid(surf->db_z_base)) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
            return GM_PM4_FALLBACK_RADV;
        }
        if (has_s && !shifted256_va_valid(surf->db_stencil_base)) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
            return GM_PM4_FALLBACK_RADV;
        }
        if ((surf->flags & RADV_DARWIN_SURF_F_HAS_HIZ) != 0u &&
            (surf->pa_sc_hiz_info == 0u || !shifted256_va_valid(surf->pa_sc_hiz_base))) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
            return GM_PM4_FALLBACK_RADV;
        }
        return GM_PM4_OK;
    }

    if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
    return GM_PM4_FALLBACK_RADV;
}

static gm_pm4_status_t validate_stage_sgprs(const radv_darwin_gfx3d_stage_sgprs_v1 *locs,
                                            uint32_t num_user_sgprs,
                                            bool is_vs,
                                            uint64_t inline_mask,
                                            gm_pm4_fallback_reason_t *out_reason) {
    if (!locs || num_user_sgprs > RADV_DARWIN_GFX3D_MAX_USER_SGPRS) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
        return GM_PM4_FALLBACK_RADV;
    }
    if (locs->reserved0 != 0u ||
        locs->reserved_loc.sgpr_idx != -1 || locs->reserved_loc.num_sgprs != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (locs->view_index.sgpr_idx != -1 || locs->view_index.num_sgprs != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (is_vs) {
        if (locs->ps_state.sgpr_idx != -1 || locs->ps_state.num_sgprs != 0u) {
            if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
            return GM_PM4_FALLBACK_RADV;
        }
    } else {
        if (locs->vs_vertex_buffers.sgpr_idx != -1 || locs->vs_vertex_buffers.num_sgprs != 0u ||
            locs->vs_base_vertex_start_instance.sgpr_idx != -1 ||
            locs->vs_base_vertex_start_instance.num_sgprs != 0u ||
            locs->ngg_lds_layout.sgpr_idx != -1 || locs->ngg_lds_layout.num_sgprs != 0u ||
            locs->ngg_state.sgpr_idx != -1 || locs->ngg_state.num_sgprs != 0u) {
            if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
            return GM_PM4_FALLBACK_RADV;
        }
    }

    uint32_t max_end = 0u;
    for (uint32_t i = 0u; i < RADV_DARWIN_COMPUTE_MAX_SETS; ++i) {
        const bool en = (locs->descriptor_sets_enabled & (1u << i)) != 0u;
        if (en) {
            if (locs->descriptor_sets[i].sgpr_idx < 0 ||
                !loc_valid(locs->descriptor_sets[i], num_user_sgprs)) {
                if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
                return GM_PM4_FALLBACK_RADV;
            }
            uint32_t end = loc_end(locs->descriptor_sets[i]);
            if (end > max_end) max_end = end;
        } else if (locs->descriptor_sets[i].sgpr_idx != -1 ||
                   locs->descriptor_sets[i].num_sgprs != 0u) {
            if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
            return GM_PM4_FALLBACK_RADV;
        }
    }

    const radv_darwin_user_sgpr_loc_v1 special[10] = {
        locs->indirect_descriptors,
        locs->push_constants,
        locs->inline_push_constants,
        locs->dynamic_descriptors,
        locs->dynamic_descriptors_offset_addr,
        locs->vs_vertex_buffers,
        locs->vs_base_vertex_start_instance,
        locs->ngg_lds_layout,
        locs->ngg_state,
        locs->ps_state,
    };
    for (uint32_t i = 0u; i < 10u; ++i) {
        if (!loc_valid(special[i], num_user_sgprs)) {
            if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
            return GM_PM4_FALLBACK_RADV;
        }
        uint32_t end = loc_end(special[i]);
        if (end > max_end) max_end = end;
    }
    if (max_end > num_user_sgprs) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
        return GM_PM4_FALLBACK_RADV;
    }

    if (inline_mask != 0ull) {
        const uint32_t n_inline = popcount64(inline_mask);
        if (locs->inline_push_constants.sgpr_idx < 0 ||
            locs->inline_push_constants.num_sgprs != n_inline) {
            if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
            return GM_PM4_FALLBACK_RADV;
        }
    }
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_validate_pso(const radv_darwin_gfx3d_pso_v1 *pso,
                                          uint32_t expected_gc_version,
                                          gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!pso) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (!gm_pm4_gc_is_gfx12(expected_gc_version) || pso->gc_version != expected_gc_version) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pso->abi_version != RADV_DARWIN_GFX3D_PM4_ABI_V1 ||
        pso->struct_size != sizeof(*pso)) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (pso->reserved[i] != 0ull) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
            return GM_PM4_FALLBACK_RADV;
        }
    }
    if (pso->color_target_count > RADV_DARWIN_GFX3D_MAX_RTS) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_MRT;
        return GM_PM4_FALLBACK_RADV;
    }
    if ((pso->flags & (RADV_DARWIN_GFX3D_F_DUAL_SRC_BLEND |
                       RADV_DARWIN_GFX3D_F_LOGIC_OP |
                       RADV_DARWIN_GFX3D_F_ALPHA_TO_COVERAGE |
                       RADV_DARWIN_GFX3D_F_RASTER_DISCARD)) != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pso->vs_code_va == 0ull || (pso->vs_code_va & 0xFFull) != 0ull ||
        !va_is_canonical_48(pso->vs_code_va) ||
        pso->ps_code_va == 0ull || (pso->ps_code_va & 0xFFull) != 0ull ||
        !va_is_canonical_48(pso->ps_code_va) ||
        pso->vs_code_size == 0u || (pso->vs_code_size & 3u) != 0u ||
        pso->ps_code_size == 0u || (pso->ps_code_size & 3u) != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_FALLBACK_RADV;
    }
    if ((pso->vs_rsrc2 & GM_GFX12_RSRC2_SCRATCH_EN) != 0u ||
        (pso->ps_rsrc2 & GM_GFX12_RSRC2_SCRATCH_EN) != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_SCRATCH_REQUIRED;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pso->vs_num_user_sgprs > RADV_DARWIN_GFX3D_MAX_USER_SGPRS ||
        pso->vs_num_user_sgprs != gfx12_rsrc2_user_sgprs(pso->vs_rsrc2) ||
        pso->ps_num_user_sgprs > RADV_DARWIN_GFX3D_MAX_USER_SGPRS ||
        pso->ps_num_user_sgprs != gfx12_rsrc2_user_sgprs(pso->ps_rsrc2)) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pso->ps_num_inputs > RADV_DARWIN_GFX3D_MAX_PS_INPUTS) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_FALLBACK_RADV;
    }

    gm_pm4_status_t st = validate_stage_sgprs(&pso->vs_sgprs, pso->vs_num_user_sgprs, true,
                                              pso->vs_inline_push_constant_mask, out_reason);
    if (st != GM_PM4_OK) return st;
    st = validate_stage_sgprs(&pso->ps_sgprs, pso->ps_num_user_sgprs, false,
                              pso->ps_inline_push_constant_mask, out_reason);
    if (st != GM_PM4_OK) return st;

    if ((pso->flags & RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE) != 0u &&
        (pso->vs_sgprs.vs_base_vertex_start_instance.sgpr_idx < 0 ||
         pso->vs_sgprs.vs_base_vertex_start_instance.num_sgprs < 2u)) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
        return GM_PM4_FALLBACK_RADV;
    }
    if ((pso->flags & RADV_DARWIN_GFX3D_F_USES_DRAW_ID) != 0u &&
        pso->vs_sgprs.vs_base_vertex_start_instance.sgpr_idx < 0) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
        return GM_PM4_FALLBACK_RADV;
    }
    if ((pso->flags & RADV_DARWIN_GFX3D_F_HAS_VERTEX_BUFFERS) != 0u &&
        pso->vs_sgprs.vs_vertex_buffers.sgpr_idx < 0) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
        return GM_PM4_FALLBACK_RADV;
    }
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_check_pass_eligibility(const gm_pm4_gfx3d_pass_desc_t *pass,
                                                    gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!pass) return GM_PM4_ERR_INVALID_ARG;

    if (!gm_pm4_gfx3d_runtime_enabled(pass->env_override, pass->gfx3d_env_override, out_reason)) {
        return GM_PM4_FALLBACK_RADV;
    }
    if (!gm_pm4_gc_is_gfx12(pass->gc_version)) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->uses_mesh_or_object || pass->uses_tessellation ||
        pass->uses_geometry_shader || pass->uses_ray_tracing) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->uses_icb) {
        if (out_reason) *out_reason = GM_PM4_FB_INDIRECT_CMD_BUFFER;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->uses_occlusion_query || pass->uses_transform_feedback) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_QUERY_OR_XFB;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->has_feedback_loop) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_FEEDBACK_LOOP;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->sample_count != 1u || pass->has_resolve) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->layer_count != 1u || pass->uses_multiview ||
        pass->uses_multi_viewport || pass->uses_programmable_sample_positions) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->render_width == 0u || pass->render_height == 0u ||
        pass->render_width > 16384u || pass->render_height > 16384u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->color_target_count > RADV_DARWIN_GFX3D_MAX_RTS ||
        (pass->color_target_count == 0u && !pass->has_depth_stencil)) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_MRT;
        return GM_PM4_FALLBACK_RADV;
    }

    for (uint32_t i = 0u; i < pass->color_target_count; ++i) {
        if (pass->color_load_ops[i] == GM_PM4_GFX3D_LOAD_CLEAR) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_LOAD_STORE;
            return GM_PM4_FALLBACK_RADV;
        }
        if (pass->color_store_ops[i] == GM_PM4_GFX3D_STORE_RESOLVE ||
            pass->color_store_ops[i] == GM_PM4_GFX3D_STORE_STORE_AND_RESOLVE) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE;
            return GM_PM4_FALLBACK_RADV;
        }
        gm_pm4_status_t st = gm_pm4_gfx3d_validate_surface(
            pass->color_targets[i], pass->gc_version, RADV_DARWIN_SURFACE_COLOR, out_reason);
        if (st != GM_PM4_OK) return st;
    }

    if (pass->has_depth_stencil) {
        if (pass->depth_load_op == GM_PM4_GFX3D_LOAD_CLEAR ||
            pass->stencil_load_op == GM_PM4_GFX3D_LOAD_CLEAR) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_LOAD_STORE;
            return GM_PM4_FALLBACK_RADV;
        }
        if (pass->depth_store_op == GM_PM4_GFX3D_STORE_RESOLVE ||
            pass->depth_store_op == GM_PM4_GFX3D_STORE_STORE_AND_RESOLVE ||
            pass->stencil_store_op == GM_PM4_GFX3D_STORE_RESOLVE ||
            pass->stencil_store_op == GM_PM4_GFX3D_STORE_STORE_AND_RESOLVE) {
            if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE;
            return GM_PM4_FALLBACK_RADV;
        }
        gm_pm4_status_t st = gm_pm4_gfx3d_validate_surface(
            pass->depth_stencil_target, pass->gc_version,
            RADV_DARWIN_SURFACE_DEPTH_STENCIL, out_reason);
        if (st != GM_PM4_OK) return st;
    }

    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_check_pso_eligibility(const radv_darwin_gfx3d_pso_v1 *pso,
                                                   uint32_t expected_gc_version,
                                                   uint32_t pass_color_count,
                                                   gm_pm4_fallback_reason_t *out_reason) {
    gm_pm4_status_t st = gm_pm4_gfx3d_validate_pso(pso, expected_gc_version, out_reason);
    if (st != GM_PM4_OK) return st;
    if (pso->color_target_count > pass_color_count) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_MRT;
        return GM_PM4_FALLBACK_RADV;
    }
    return GM_PM4_OK;
}

/* ---- IB buffer management & low-level packet emitters ---- */

static gm_pm4_status_t ib_reserve(gm_pm4_gfx3d_encoder_t *enc, uint32_t extra_dw) {
    if (!enc || enc->overflowed) return GM_PM4_ERR_IB_OVERFLOW;
    if (extra_dw > enc->max_dw || enc->len_dw > enc->max_dw - extra_dw) {
        enc->overflowed = true;
        return GM_PM4_ERR_IB_OVERFLOW;
    }
    uint32_t need = enc->len_dw + extra_dw;
    if (need <= enc->cap_dw) return GM_PM4_OK;
    if (!enc->growable) {
        enc->overflowed = true;
        return GM_PM4_ERR_IB_OVERFLOW;
    }
    uint32_t next_cap = enc->cap_dw ? enc->cap_dw : 512u;
    while (next_cap < need) {
        if (next_cap >= enc->max_dw / 2u) {
            next_cap = enc->max_dw;
            break;
        }
        next_cap *= 2u;
    }
    uint32_t *nb = (uint32_t *)realloc(enc->buf, (size_t)next_cap * sizeof(uint32_t));
    if (!nb) return GM_PM4_ERR_OOM;
    enc->buf = nb;
    enc->cap_dw = next_cap;
    return GM_PM4_OK;
}

static void emit_dw(gm_pm4_gfx3d_encoder_t *enc, uint32_t w) {
    enc->buf[enc->len_dw++] = w;
}

static void emit_sh_reg(gm_pm4_gfx3d_encoder_t *enc, uint32_t reg_byte, uint32_t val) {
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_SET_SH_REG, 1u));
    emit_dw(enc, gm_gfx12_sh_reg_off(reg_byte));
    emit_dw(enc, val);
}

static void emit_sh_seq(gm_pm4_gfx3d_encoder_t *enc, uint32_t reg_byte,
                        const uint32_t *vals, uint32_t count) {
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_SET_SH_REG, count));
    emit_dw(enc, gm_gfx12_sh_reg_off(reg_byte));
    for (uint32_t i = 0u; i < count; ++i) emit_dw(enc, vals[i]);
}

static void emit_ctx_reg(gm_pm4_gfx3d_encoder_t *enc, uint32_t reg_byte, uint32_t val) {
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, 1u));
    emit_dw(enc, gm_gfx12_ctx_reg_off(reg_byte));
    emit_dw(enc, val);
}

static void emit_ctx_seq(gm_pm4_gfx3d_encoder_t *enc, uint32_t reg_byte,
                         const uint32_t *vals, uint32_t count) {
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, count));
    emit_dw(enc, gm_gfx12_ctx_reg_off(reg_byte));
    for (uint32_t i = 0u; i < count; ++i) emit_dw(enc, vals[i]);
}

static void emit_ucfg_reg(gm_pm4_gfx3d_encoder_t *enc, uint32_t reg_byte, uint32_t val) {
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_SET_UCONFIG_REG, 1u));
    emit_dw(enc, gm_gfx12_ucfg_reg_off(reg_byte));
    emit_dw(enc, val);
}

static void emit_ucfg_reg_index(gm_pm4_gfx3d_encoder_t *enc, uint32_t reg_byte,
                                uint32_t idx, uint32_t val) {
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_SET_UCONFIG_REG_INDEX, 1u));
    emit_dw(enc, gm_gfx12_ucfg_reg_off(reg_byte) | ((idx & 0xFu) << 28));
    emit_dw(enc, val);
}

static uint32_t user_data_run_dwords(uint32_t dirty_mask) {
    uint32_t dw = 0u;
    uint32_t i = 0u;
    while (i < RADV_DARWIN_GFX3D_MAX_USER_SGPRS) {
        if ((dirty_mask & (1u << i)) == 0u) {
            ++i;
            continue;
        }
        uint32_t run = 0u;
        while (i + run < RADV_DARWIN_GFX3D_MAX_USER_SGPRS &&
               (dirty_mask & (1u << (i + run))) != 0u) {
            ++run;
        }
        dw += 2u + run;
        i += run;
    }
    return dw;
}

static void emit_user_data_runs(gm_pm4_gfx3d_encoder_t *enc,
                                uint32_t base_reg_byte,
                                const uint32_t pending[RADV_DARWIN_GFX3D_MAX_USER_SGPRS],
                                uint32_t dirty_mask,
                                uint32_t hw_vals[RADV_DARWIN_GFX3D_MAX_USER_SGPRS],
                                uint32_t *hw_valid_mask) {
    uint32_t i = 0u;
    while (i < RADV_DARWIN_GFX3D_MAX_USER_SGPRS) {
        if ((dirty_mask & (1u << i)) == 0u) {
            ++i;
            continue;
        }
        uint32_t run = 0u;
        while (i + run < RADV_DARWIN_GFX3D_MAX_USER_SGPRS &&
               (dirty_mask & (1u << (i + run))) != 0u) {
            ++run;
        }
        emit_sh_seq(enc, base_reg_byte + i * 4u, &pending[i], run);
        for (uint32_t j = 0u; j < run; ++j) {
            hw_vals[i + j] = pending[i + j];
            *hw_valid_mask |= (1u << (i + j));
        }
        i += run;
    }
}

/* ---- Encoder lifecycle ---- */

gm_pm4_status_t gm_pm4_gfx3d_encoder_init_fixed(gm_pm4_gfx3d_encoder_t *enc,
                                                uint32_t gc_version,
                                                uint32_t *ib_buf,
                                                uint32_t cap_dw) {
    if (!enc || !ib_buf || cap_dw == 0u || cap_dw > GM_GFX12_MAX_IB_DWORDS) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!gm_pm4_gc_is_gfx12(gc_version)) return GM_PM4_ERR_INVALID_ARG;
    memset(enc, 0, sizeof(*enc));
    enc->buf = ib_buf;
    enc->cap_dw = cap_dw;
    enc->max_dw = cap_dw;
    enc->growable = false;
    enc->gc_version = gc_version;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_encoder_init_growable(gm_pm4_gfx3d_encoder_t *enc,
                                                   uint32_t gc_version,
                                                   uint32_t initial_cap_dw,
                                                   uint32_t max_dw) {
    if (!enc || initial_cap_dw == 0u) return GM_PM4_ERR_INVALID_ARG;
    if (!gm_pm4_gc_is_gfx12(gc_version)) return GM_PM4_ERR_INVALID_ARG;
    if (max_dw == 0u || max_dw > GM_GFX12_MAX_IB_DWORDS) max_dw = GM_GFX12_MAX_IB_DWORDS;
    if (initial_cap_dw > max_dw) initial_cap_dw = max_dw;
    uint32_t *buf = (uint32_t *)malloc((size_t)initial_cap_dw * sizeof(uint32_t));
    if (!buf) return GM_PM4_ERR_OOM;
    memset(enc, 0, sizeof(*enc));
    enc->buf = buf;
    enc->cap_dw = initial_cap_dw;
    enc->max_dw = max_dw;
    enc->growable = true;
    enc->gc_version = gc_version;
    return GM_PM4_OK;
}

void gm_pm4_gfx3d_encoder_destroy(gm_pm4_gfx3d_encoder_t *enc) {
    if (!enc) return;
    if (enc->growable) free(enc->buf);
    memset(enc, 0, sizeof(*enc));
}

/* ---- Render pass begin ---- */

gm_pm4_status_t gm_pm4_gfx3d_begin_pass(gm_pm4_gfx3d_encoder_t *enc,
                                        const gm_pm4_gfx3d_pass_desc_t *pass,
                                        gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !pass || enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (pass->gc_version != enc->gc_version) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }

    gm_pm4_status_t elig = gm_pm4_gfx3d_check_pass_eligibility(pass, out_reason);
    if (elig != GM_PM4_OK) return elig;

    const bool has_hiz = pass->has_depth_stencil &&
                         ((pass->depth_stencil_target->flags & RADV_DARWIN_SURF_F_HAS_HIZ) != 0u);

    /* Exact dword count for atomic reserve:
     * CONTEXT_CONTROL (3) + CLEAR_STATE (2) = 5
     * Per active CB (0..n-1): 7 (BASE..FDCC) + 4 (ATTRIB2..3) + 3 (BASE_EXT) + 3 (INFO) = 17
     * Per unused CB (n..3): 3 (INFO = 0)
     * DB active: 5 (CTRL+VIEW+VIEW1) + 14 (OVERRIDE2..STENCIL_WRITE_BASE_HI) + 3 (HIZ_INFO) + (has_hiz ? 5 : 0)
     * DB null:   3 (OVERRIDE2) + 4 (Z_INFO+STENCIL_INFO) + 3 (HIZ_INFO) = 10
     * Screen scissor (4) + Window scissor (4) + VTE (3) + SC_MODE0 (3) = 14
     */
    uint32_t need_dw = 5u + 14u;
    need_dw += pass->color_target_count * 17u;
    need_dw += (RADV_DARWIN_GFX3D_MAX_RTS - pass->color_target_count) * 3u;
    if (pass->has_depth_stencil) {
        need_dw += 5u + 14u + 3u + (has_hiz ? 5u : 0u);
    } else {
        need_dw += 10u;
    }

    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    /* 1. CONTEXT_CONTROL + CLEAR_STATE */
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_CONTEXT_CONTROL, 1u));
    emit_dw(enc, 0x80000001u);
    emit_dw(enc, 0x80000001u);
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_CLEAR_STATE, 0u));
    emit_dw(enc, 0u);

    /* 2. RADV-exported CB_COLOR0..3 register descriptors (including GFX12 FDCC/DCC) */
    for (uint32_t i = 0u; i < pass->color_target_count; ++i) {
        const radv_darwin_surface_desc_v1 *cb = pass->color_targets[i];
        const uint32_t base_off = i * GM_GFX12_CB_COLOR_STRIDE;
        const uint32_t cb_blk1[5] = {
            (uint32_t)(cb->cb_color_base & 0xFFFFFFFFull),
            cb->cb_color_view,
            cb->cb_color_view2,
            cb->cb_color_attrib,
            cb->cb_color_fdcc_control
        };
        const uint32_t cb_blk2[2] = {
            cb->cb_color_attrib2,
            cb->cb_color_attrib3
        };
        emit_ctx_seq(enc, GM_R_028C60_CB_COLOR0_BASE + base_off, cb_blk1, 5u);
        emit_ctx_seq(enc, GM_R_028C78_CB_COLOR0_ATTRIB2 + base_off, cb_blk2, 2u);
        emit_ctx_reg(enc, GM_R_028E40_CB_COLOR0_BASE_EXT + i * GM_GFX12_CB_COLOR_EXT_STRIDE,
                     (uint32_t)((cb->cb_color_base >> 32) & 0xFFull));
        emit_ctx_reg(enc, GM_R_028EC0_CB_COLOR0_INFO + i * GM_GFX12_CB_COLOR_INFO_STRIDE,
                     cb->cb_color_info);
    }
    for (uint32_t i = pass->color_target_count; i < RADV_DARWIN_GFX3D_MAX_RTS; ++i) {
        emit_ctx_reg(enc, GM_R_028EC0_CB_COLOR0_INFO + i * GM_GFX12_CB_COLOR_INFO_STRIDE, 0u);
    }

    /* 3. RADV-exported DB_Z / DB_STENCIL / GFX12 HiZ descriptors (or null DB state) */
    if (pass->has_depth_stencil) {
        const radv_darwin_surface_desc_v1 *ds = pass->depth_stencil_target;
        const uint32_t db_hdr[3] = {
            ds->db_render_control,
            ds->db_depth_view,
            ds->db_depth_view1
        };
        const uint32_t z_lo = (uint32_t)(ds->db_z_base & 0xFFFFFFFFull);
        const uint32_t z_hi = (uint32_t)((ds->db_z_base >> 32) & 0xFFull);
        const uint32_t s_lo = (uint32_t)(ds->db_stencil_base & 0xFFFFFFFFull);
        const uint32_t s_hi = (uint32_t)((ds->db_stencil_base >> 32) & 0xFFull);
        const uint32_t db_body[12] = {
            ds->db_render_override2,
            ds->db_depth_size_xy,
            ds->db_z_info,
            ds->db_stencil_info,
            z_lo, z_hi, z_lo, z_hi,
            s_lo, s_hi, s_lo, s_hi
        };
        emit_ctx_seq(enc, GM_R_028000_DB_RENDER_CONTROL, db_hdr, 3u);
        emit_ctx_seq(enc, GM_R_028010_DB_RENDER_OVERRIDE2, db_body, 12u);
        emit_ctx_reg(enc, GM_R_028B94_PA_SC_HIZ_INFO, ds->pa_sc_hiz_info);
        if (has_hiz) {
            const uint32_t hiz_regs[3] = {
                (uint32_t)(ds->pa_sc_hiz_base & 0xFFFFFFFFull),
                (uint32_t)((ds->pa_sc_hiz_base >> 32) & 0xFFull),
                ds->pa_sc_hiz_size_xy
            };
            emit_ctx_seq(enc, GM_R_028B9C_PA_SC_HIZ_BASE, hiz_regs, 3u);
        }
        enc->pass_has_depth = (ds->flags & RADV_DARWIN_SURF_F_HAS_DEPTH) != 0u;
        enc->pass_has_stencil = (ds->flags & RADV_DARWIN_SURF_F_HAS_STENCIL) != 0u;
        enc->pass_has_hiz = has_hiz;
        enc->pass_hiz_wa_partial = has_hiz &&
                                   ((ds->flags & RADV_DARWIN_SURF_F_HIZ_WA_PARTIAL) != 0u);
    } else {
        const uint32_t null_zs[2] = { 0u, GM_DB_STENCIL_INFO_TILE_STENCIL_DISABLE };
        emit_ctx_reg(enc, GM_R_028010_DB_RENDER_OVERRIDE2, GM_DB_RENDER_OVERRIDE2_CENTROID_MODE_1);
        emit_ctx_seq(enc, GM_R_028018_DB_Z_INFO, null_zs, 2u);
        emit_ctx_reg(enc, GM_R_028B94_PA_SC_HIZ_INFO, 0u);
        enc->pass_has_depth = false;
        enc->pass_has_stencil = false;
        enc->pass_has_hiz = false;
        enc->pass_hiz_wa_partial = false;
    }

    /* 4. Screen scissor (exclusive width/height) and GFX12 window scissor (inclusive BR = max-1) */
    const uint32_t screen_sc[2] = {
        0u,
        (pass->render_width & 0xFFFFu) | ((pass->render_height & 0xFFFFu) << 16)
    };
    const uint32_t win_sc[2] = {
        0u,
        ((pass->render_width - 1u) & 0xFFFFu) | (((pass->render_height - 1u) & 0xFFFFu) << 16)
    };
    emit_ctx_seq(enc, GM_R_028180_PA_SC_SCREEN_SCISSOR_TL, screen_sc, 2u);
    emit_ctx_seq(enc, GM_R_028204_PA_SC_WINDOW_SCISSOR_TL, win_sc, 2u);
    emit_ctx_reg(enc, GM_R_028814_PA_CL_VTE_CNTL, GM_PA_CL_VTE_VPORT_XYZ_W0);
    emit_ctx_reg(enc, GM_R_028A48_PA_SC_MODE_CNTL_0, GM_PA_SC_MODE0_VPORT_SCISSOR_EN);

    enc->pass_active = true;
    enc->emitted_clear_state = true;
    enc->render_w = pass->render_width;
    enc->render_h = pass->render_height;
    enc->pass_color_count = pass->color_target_count;

    /* Default full-render-area viewport and scissor until overridden by caller. */
    enc->pending_viewport = (gm_pm4_gfx3d_viewport_t){
        0.0f, 0.0f, (float)pass->render_width, (float)pass->render_height, 0.0f, 1.0f, false
    };
    enc->has_pending_viewport = true;
    enc->pending_scissor = (gm_pm4_gfx3d_scissor_t){
        0, 0, pass->render_width, pass->render_height
    };
    enc->has_pending_scissor = true;

    return GM_PM4_OK;
}

/* ---- Dirty-tracked dynamic & pipeline state setters ---- */

gm_pm4_status_t gm_pm4_gfx3d_set_pso(gm_pm4_gfx3d_encoder_t *enc,
                                     const radv_darwin_gfx3d_pso_v1 *pso,
                                     gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    gm_pm4_status_t st = gm_pm4_gfx3d_check_pso_eligibility(
        pso, enc->gc_version, enc->pass_color_count, out_reason);
    if (st != GM_PM4_OK) return st;

    const bool changed = !enc->has_pending_pso ||
                         (memcmp(&enc->pending_pso, pso, sizeof(*pso)) != 0);
    if (changed) {
        enc->pending_pso = *pso;
        enc->has_pending_pso = true;
        enc->pending_vs_ud_mask = 0u;
        enc->pending_ps_ud_mask = 0u;
        if (pso->vs_sgprs.ngg_lds_layout.sgpr_idx >= 0) {
            uint32_t idx = (uint32_t)pso->vs_sgprs.ngg_lds_layout.sgpr_idx;
            enc->pending_vs_ud[idx] = pso->vs_ngg_lds_layout_val;
            enc->pending_vs_ud_mask |= (1u << idx);
        }
    }
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_set_viewport(gm_pm4_gfx3d_encoder_t *enc,
                                          const gm_pm4_gfx3d_viewport_t *vp) {
    if (!enc || !vp || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (!isfinite(vp->x) || !isfinite(vp->y) || !isfinite(vp->width) || !isfinite(vp->height) ||
        !isfinite(vp->min_depth) || !isfinite(vp->max_depth)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    enc->pending_viewport = *vp;
    enc->has_pending_viewport = true;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_set_scissor(gm_pm4_gfx3d_encoder_t *enc,
                                         const gm_pm4_gfx3d_scissor_t *scissor) {
    if (!enc || !scissor || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    enc->pending_scissor = *scissor;
    enc->has_pending_scissor = true;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_set_cull_and_front_face(gm_pm4_gfx3d_encoder_t *enc,
                                                     gm_pm4_gfx3d_cull_mode_t cull,
                                                     gm_pm4_gfx3d_front_face_t front_face,
                                                     bool wireframe) {
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if ((uint32_t)cull > (uint32_t)GM_PM4_GFX3D_CULL_FRONT_AND_BACK ||
        (uint32_t)front_face > (uint32_t)GM_PM4_GFX3D_FRONT_CW) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    enc->pending_cull = cull;
    enc->pending_front_face = front_face;
    enc->pending_wireframe = wireframe;
    enc->has_pending_raster_override = true;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_set_stencil_ref_masks(gm_pm4_gfx3d_encoder_t *enc,
                                                   uint8_t front_ref,
                                                   uint8_t back_ref,
                                                   uint8_t front_read_mask,
                                                   uint8_t back_read_mask,
                                                   uint8_t front_write_mask,
                                                   uint8_t back_write_mask) {
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    enc->pending_stencil_ref = (uint32_t)front_ref | ((uint32_t)back_ref << 8);
    enc->pending_stencil_read_mask = (uint32_t)front_read_mask | ((uint32_t)back_read_mask << 8);
    enc->pending_stencil_write_mask = (uint32_t)front_write_mask | ((uint32_t)back_write_mask << 8);
    enc->has_pending_stencil_masks = true;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_set_depth_stencil_override(gm_pm4_gfx3d_encoder_t *enc,
                                                        uint32_t db_depth_control,
                                                        uint32_t db_stencil_control) {
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    enc->pending_db_depth_control = db_depth_control;
    enc->pending_db_stencil_control = db_stencil_control;
    enc->has_pending_ds_override = true;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_set_blend_constants(gm_pm4_gfx3d_encoder_t *enc,
                                                 const float rgba[4]) {
    if (!enc || !rgba || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!isfinite(rgba[i])) return GM_PM4_ERR_INVALID_ARG;
        enc->pending_blend_const_bits[i] = f32_to_u32(rgba[i]);
    }
    enc->has_pending_blend_const = true;
    return GM_PM4_OK;
}

static bool map_topology(gm_pm4_gfx3d_topology_t topo, uint32_t *out_vgt_pt, uint32_t *out_gs_out) {
    switch (topo) {
        case GM_PM4_GFX3D_TOPO_POINT_LIST:
            *out_vgt_pt = GM_VGT_PT_POINTLIST;
            *out_gs_out = GM_VGT_OUTPRIM_POINTLIST;
            return true;
        case GM_PM4_GFX3D_TOPO_LINE_LIST:
            *out_vgt_pt = GM_VGT_PT_LINELIST;
            *out_gs_out = GM_VGT_OUTPRIM_LINESTRIP;
            return true;
        case GM_PM4_GFX3D_TOPO_LINE_STRIP:
            *out_vgt_pt = GM_VGT_PT_LINESTRIP;
            *out_gs_out = GM_VGT_OUTPRIM_LINESTRIP;
            return true;
        case GM_PM4_GFX3D_TOPO_TRIANGLE_LIST:
            *out_vgt_pt = GM_VGT_PT_TRILIST;
            *out_gs_out = GM_VGT_OUTPRIM_TRISTRIP;
            return true;
        case GM_PM4_GFX3D_TOPO_TRIANGLE_STRIP:
            *out_vgt_pt = GM_VGT_PT_TRISTRIP;
            *out_gs_out = GM_VGT_OUTPRIM_TRISTRIP;
            return true;
        default:
            return false;
    }
}

gm_pm4_status_t gm_pm4_gfx3d_set_primitive_topology(gm_pm4_gfx3d_encoder_t *enc,
                                                    gm_pm4_gfx3d_topology_t topology,
                                                    gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    uint32_t vgt_pt = 0u, gs_out = 0u;
    if (!map_topology(topology, &vgt_pt, &gs_out)) {
        if (out_reason) {
            *out_reason = (topology == GM_PM4_GFX3D_TOPO_PATCH_LIST)
                              ? GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE
                              : GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        }
        return GM_PM4_FALLBACK_RADV;
    }
    enc->pending_topology = topology;
    enc->has_pending_topology = true;
    return GM_PM4_OK;
}

static gm_pm4_status_t write_va_sgpr_loc(uint32_t sgprs[RADV_DARWIN_GFX3D_MAX_USER_SGPRS],
                                         uint32_t *mask,
                                         radv_darwin_user_sgpr_loc_v1 loc,
                                         uint64_t va,
                                         uint32_t address32_hi,
                                         gm_pm4_fallback_reason_t *out_reason) {
    if (loc.sgpr_idx < 0 || loc.num_sgprs == 0u) return GM_PM4_OK;
    const uint32_t idx = (uint32_t)loc.sgpr_idx;
    if (loc.num_sgprs == 1u) {
        if (!va_matches_addr32_hi(va, address32_hi)) {
            if (out_reason) *out_reason = GM_PM4_FB_VA_OUTSIDE_ADDR32_HI;
            return GM_PM4_FALLBACK_RADV;
        }
        if ((*mask & (1u << idx)) != 0u) {
            if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
            return GM_PM4_FALLBACK_RADV;
        }
        sgprs[idx] = (uint32_t)(va & 0xFFFFFFFFull);
        *mask |= (1u << idx);
        return GM_PM4_OK;
    }
    if (loc.num_sgprs == 2u) {
        if (va == 0ull || !va_is_canonical_48(va)) {
            if (out_reason) *out_reason = GM_PM4_FB_VA_OUTSIDE_ADDR32_HI;
            return GM_PM4_FALLBACK_RADV;
        }
        if (idx + 1u >= RADV_DARWIN_GFX3D_MAX_USER_SGPRS ||
            (*mask & ((1u << idx) | (1u << (idx + 1u)))) != 0u) {
            if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
            return GM_PM4_FALLBACK_RADV;
        }
        sgprs[idx] = (uint32_t)(va & 0xFFFFFFFFull);
        sgprs[idx + 1u] = (uint32_t)(va >> 32);
        *mask |= (1u << idx) | (1u << (idx + 1u));
        return GM_PM4_OK;
    }
    if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
    return GM_PM4_FALLBACK_RADV;
}

static gm_pm4_status_t encode_stage_bindings(const radv_darwin_gfx3d_stage_sgprs_v1 *locs,
                                             uint64_t inline_mask,
                                             uint32_t address32_hi,
                                             bool is_vs,
                                             uint32_t ngg_lds_layout_val,
                                             const gm_pm4_gfx3d_stage_bindings_t *binds,
                                             uint32_t out_sgprs[RADV_DARWIN_GFX3D_MAX_USER_SGPRS],
                                             uint32_t *out_mask,
                                             gm_pm4_fallback_reason_t *out_reason) {
    uint32_t sgprs[RADV_DARWIN_GFX3D_MAX_USER_SGPRS];
    memset(sgprs, 0, sizeof(sgprs));
    uint32_t mask = 0u;
    gm_pm4_status_t st = GM_PM4_OK;

    if (locs->indirect_descriptors.sgpr_idx >= 0) {
        st = write_va_sgpr_loc(sgprs, &mask, locs->indirect_descriptors,
                               binds->indirect_desc_va, address32_hi, out_reason);
        if (st != GM_PM4_OK) return st;
    } else {
        for (uint32_t s = 0u; s < RADV_DARWIN_COMPUTE_MAX_SETS; ++s) {
            if ((locs->descriptor_sets_enabled & (1u << s)) == 0u) continue;
            if ((binds->set_valid_mask & (1u << s)) == 0u) {
                if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
                return GM_PM4_FALLBACK_RADV;
            }
            st = write_va_sgpr_loc(sgprs, &mask, locs->descriptor_sets[s],
                                   binds->set_vas[s], address32_hi, out_reason);
            if (st != GM_PM4_OK) return st;
        }
    }

    if (locs->push_constants.sgpr_idx >= 0) {
        st = write_va_sgpr_loc(sgprs, &mask, locs->push_constants,
                               binds->push_const_va, address32_hi, out_reason);
        if (st != GM_PM4_OK) return st;
    }

    if (locs->inline_push_constants.sgpr_idx >= 0) {
        uint32_t k = 0u;
        const uint32_t base = (uint32_t)locs->inline_push_constants.sgpr_idx;
        for (uint32_t bit = 0u; bit < 64u; ++bit) {
            if ((inline_mask & (1ull << bit)) == 0ull) continue;
            const uint64_t off = (uint64_t)bit * 4ull;
            if (!binds->push_data || off + 4ull > (uint64_t)binds->push_data_size) {
                if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
                return GM_PM4_FALLBACK_RADV;
            }
            uint32_t dw = 0u;
            memcpy(&dw, binds->push_data + off, sizeof(dw));
            const uint32_t idx = base + k++;
            if (idx >= RADV_DARWIN_GFX3D_MAX_USER_SGPRS || (mask & (1u << idx)) != 0u) {
                if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
                return GM_PM4_FALLBACK_RADV;
            }
            sgprs[idx] = dw;
            mask |= (1u << idx);
        }
        if (k != locs->inline_push_constants.num_sgprs) {
            if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
            return GM_PM4_FALLBACK_RADV;
        }
    }

    if (locs->dynamic_descriptors.sgpr_idx >= 0) {
        st = write_va_sgpr_loc(sgprs, &mask, locs->dynamic_descriptors,
                               binds->dynamic_desc_va, address32_hi, out_reason);
        if (st != GM_PM4_OK) return st;
    }
    if (locs->dynamic_descriptors_offset_addr.sgpr_idx >= 0) {
        st = write_va_sgpr_loc(sgprs, &mask, locs->dynamic_descriptors_offset_addr,
                               binds->dynamic_desc_offset_va, address32_hi, out_reason);
        if (st != GM_PM4_OK) return st;
    }

    if (is_vs) {
        if (locs->vs_vertex_buffers.sgpr_idx >= 0) {
            st = write_va_sgpr_loc(sgprs, &mask, locs->vs_vertex_buffers,
                                   binds->vertex_buffers_va, address32_hi, out_reason);
            if (st != GM_PM4_OK) return st;
        }
        if (locs->ngg_lds_layout.sgpr_idx >= 0) {
            const uint32_t idx = (uint32_t)locs->ngg_lds_layout.sgpr_idx;
            if ((mask & (1u << idx)) != 0u) {
                if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
                return GM_PM4_FALLBACK_RADV;
            }
            sgprs[idx] = ngg_lds_layout_val;
            mask |= (1u << idx);
        }
        if (locs->ngg_state.sgpr_idx >= 0) {
            const uint32_t idx = (uint32_t)locs->ngg_state.sgpr_idx;
            if ((mask & (1u << idx)) != 0u) {
                if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
                return GM_PM4_FALLBACK_RADV;
            }
            sgprs[idx] = binds->ngg_state;
            mask |= (1u << idx);
        }
    } else {
        if (locs->ps_state.sgpr_idx >= 0) {
            const uint32_t idx = (uint32_t)locs->ps_state.sgpr_idx;
            if ((mask & (1u << idx)) != 0u) {
                if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
                return GM_PM4_FALLBACK_RADV;
            }
            sgprs[idx] = binds->ps_state;
            mask |= (1u << idx);
        }
    }

    memcpy(out_sgprs, sgprs, sizeof(sgprs));
    *out_mask = mask;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_set_bindings(gm_pm4_gfx3d_encoder_t *enc,
                                          const gm_pm4_gfx3d_bindings_t *bindings,
                                          gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !bindings || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (!enc->has_pending_pso) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }

    uint32_t vs_ud[RADV_DARWIN_GFX3D_MAX_USER_SGPRS];
    uint32_t ps_ud[RADV_DARWIN_GFX3D_MAX_USER_SGPRS];
    uint32_t vs_mask = 0u, ps_mask = 0u;

    gm_pm4_status_t st = encode_stage_bindings(&enc->pending_pso.vs_sgprs,
                                               enc->pending_pso.vs_inline_push_constant_mask,
                                               enc->pending_pso.address32_hi,
                                               true,
                                               enc->pending_pso.vs_ngg_lds_layout_val,
                                               &bindings->vs,
                                               vs_ud, &vs_mask, out_reason);
    if (st != GM_PM4_OK) return st;

    st = encode_stage_bindings(&enc->pending_pso.ps_sgprs,
                               enc->pending_pso.ps_inline_push_constant_mask,
                               enc->pending_pso.address32_hi,
                               false,
                               0u,
                               &bindings->ps,
                               ps_ud, &ps_mask, out_reason);
    if (st != GM_PM4_OK) return st;

    memcpy(enc->pending_vs_ud, vs_ud, sizeof(vs_ud));
    enc->pending_vs_ud_mask = vs_mask;
    memcpy(enc->pending_ps_ud, ps_ud, sizeof(ps_ud));
    enc->pending_ps_ud_mask = ps_mask;
    return GM_PM4_OK;
}

/* ---- Dirty-state flush before draw packets ---- */

static void compute_viewport_dwords(const gm_pm4_gfx3d_viewport_t *vp,
                                    uint32_t out_dw[8],
                                    uint32_t *out_db_vp_ctrl) {
    const float xscale  = vp->width * 0.5f;
    const float xoffset = vp->x + vp->width * 0.5f;
    const float yscale  = vp->height * 0.5f;
    const float yoffset = vp->y + vp->height * 0.5f;
    const float zscale  = vp->max_depth - vp->min_depth;
    const float zoffset = vp->min_depth;
    const float zmin    = (vp->min_depth < vp->max_depth) ? vp->min_depth : vp->max_depth;
    const float zmax    = (vp->min_depth < vp->max_depth) ? vp->max_depth : vp->min_depth;

    out_dw[0] = f32_to_u32(xscale);
    out_dw[1] = f32_to_u32(xoffset);
    out_dw[2] = f32_to_u32(yscale);
    out_dw[3] = f32_to_u32(yoffset);
    out_dw[4] = f32_to_u32(zscale);
    out_dw[5] = f32_to_u32(zoffset);
    out_dw[6] = f32_to_u32(zmin);
    out_dw[7] = f32_to_u32(zmax);
    *out_db_vp_ctrl = vp->disable_depth_clamp ? GM_DB_VIEWPORT_CONTROL_DISABLE_CLAMP : 0u;
}

static void compute_gfx12_scissor_words(const gm_pm4_gfx3d_scissor_t *sc,
                                        uint32_t *out_tl,
                                        uint32_t *out_br) {
    int64_t x0 = sc->x < 0 ? 0 : (int64_t)sc->x;
    int64_t y0 = sc->y < 0 ? 0 : (int64_t)sc->y;
    int64_t x1 = (int64_t)sc->x + (int64_t)sc->width;
    int64_t y1 = (int64_t)sc->y + (int64_t)sc->height;
    if (x0 > 16384) x0 = 16384;
    if (y0 > 16384) y0 = 16384;
    if (x1 > 16384) x1 = 16384;
    if (y1 > 16384) y1 = 16384;

    uint32_t minx, miny, maxx, maxy;
    if (x1 <= x0 || y1 <= y0) {
        /* GFX12 BR bounds are inclusive: empty scissor is TL=(1,1), BR=(0,0). */
        minx = 1u;
        miny = 1u;
        maxx = 1u;
        maxy = 1u;
    } else {
        minx = (uint32_t)x0;
        miny = (uint32_t)y0;
        maxx = (uint32_t)x1;
        maxy = (uint32_t)y1;
    }
    *out_tl = (minx & 0xFFFFu) | ((miny & 0xFFFFu) << 16);
    *out_br = ((maxx - 1u) & 0xFFFFu) | (((maxy - 1u) & 0xFFFFu) << 16);
}

static uint32_t compute_pso_dwords(const radv_darwin_gfx3d_pso_v1 *pso) {
    /* VS SH: HI_ES (3) + RSRC4..RSRC2 (6) + GS_OUT_CONFIG_PS (3) = 12
     * PS SH: RSRC4..RSRC2 (7)
     * CTX:   PA_CL_VS_OUT_CNTL (3) + VGT_GS_INSTANCE_CNT (3) + SPI_IDX..PS_INPUT_ADDR (9) +
     *        SPI_PS_IN_CONTROL (3) + GE_MAX_OUT (3) + GE_NGG_SUBGRP (3) +
     *        VGT_SHADER_STAGES_EN (3) + VGT_DRAW_PAYLOAD (3) + DB_SHADER_CONTROL (3) +
     *        PA_SC_HISZ_CONTROL (3) + PA_SC_MODE_CNTL_1 (3) + CB_TARGET..COLOR_CTRL (5) = 44
     * PS inputs: ps_num_inputs > 0 ? (2 + ps_num_inputs) : 0
     * Blend:     color_target_count > 0 ? (2 + n) + (2 + n) : 0
     * UCFG:  GE_CNTL (3) + VGT_PRIMITIVEID_EN (3) = 6
     */
    uint32_t dw = 12u + 7u + 44u + 6u;
    if (pso->ps_num_inputs > 0u) dw += 2u + pso->ps_num_inputs;
    if (pso->color_target_count > 0u) dw += (2u + pso->color_target_count) * 2u;
    return dw;
}

static void emit_pso_state(gm_pm4_gfx3d_encoder_t *enc, const radv_darwin_gfx3d_pso_v1 *pso) {
    /* 1. GFX12 NGG-VS SH registers (0xB218 HI_ES; contiguous 0xB220..0xB22C; 0xB0C4 GS_OUT_CONFIG) */
    emit_sh_reg(enc, GM_R_00B218_SPI_SHADER_PGM_HI_ES,
                (uint32_t)((pso->vs_code_va >> 40) & 0xFFull));
    const uint32_t vs_sh[4] = {
        pso->vs_rsrc4,
        (uint32_t)(pso->vs_code_va >> 8),
        pso->vs_rsrc1,
        pso->vs_rsrc2
    };
    emit_sh_seq(enc, GM_R_00B220_SPI_SHADER_PGM_RSRC4_GS, vs_sh, 4u);
    emit_sh_reg(enc, GM_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS, pso->spi_shader_gs_out_config_ps);

    /* 2. GFX12 PS SH registers (contiguous 0xB01C..0xB02C) */
    const uint32_t ps_sh[5] = {
        pso->ps_rsrc4,
        (uint32_t)(pso->ps_code_va >> 8),
        (uint32_t)((pso->ps_code_va >> 40) & 0xFFull),
        pso->ps_rsrc1,
        pso->ps_rsrc2
    };
    emit_sh_seq(enc, GM_R_00B01C_SPI_SHADER_PGM_RSRC4_PS, ps_sh, 5u);

    /* 3. GFX12 Context registers exported from RADV */
    emit_ctx_reg(enc, GM_R_028818_PA_CL_VS_OUT_CNTL, pso->pa_cl_vs_out_cntl);
    emit_ctx_reg(enc, GM_R_028B3C_VGT_GS_INSTANCE_CNT, pso->vgt_gs_instance_cnt);

    const uint32_t spi_blk[7] = {
        pso->spi_shader_idx_format,
        pso->spi_shader_pos_format,
        pso->spi_shader_z_format,
        pso->spi_shader_col_format,
        pso->spi_baryc_cntl,
        pso->spi_ps_input_ena,
        pso->spi_ps_input_addr
    };
    emit_ctx_seq(enc, GM_R_028648_SPI_SHADER_IDX_FORMAT, spi_blk, 7u);
    emit_ctx_reg(enc, GM_R_028640_SPI_PS_IN_CONTROL, pso->spi_ps_in_control);
    if (pso->ps_num_inputs > 0u) {
        emit_ctx_seq(enc, GM_R_028664_SPI_PS_INPUT_CNTL_0,
                     pso->spi_ps_input_cntl, pso->ps_num_inputs);
    }

    emit_ctx_reg(enc, GM_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP, pso->ge_max_output_per_subgroup);
    emit_ctx_reg(enc, GM_R_028B4C_GE_NGG_SUBGRP_CNTL, pso->ge_ngg_subgrp_cntl);
    emit_ctx_reg(enc, GM_R_028A98_VGT_SHADER_STAGES_EN, pso->vgt_shader_stages_en);
    emit_ctx_reg(enc, GM_R_028AA0_VGT_DRAW_PAYLOAD_CNTL, pso->vgt_draw_payload_cntl);
    emit_ctx_reg(enc, GM_R_02806C_DB_SHADER_CONTROL, pso->db_shader_control);
    emit_ctx_reg(enc, GM_R_028BBC_PA_SC_HISZ_CONTROL, pso->pa_sc_hisz_control);
    emit_ctx_reg(enc, GM_R_028A4C_PA_SC_MODE_CNTL_1,
                 enc->pass_has_hiz ? pso->pa_sc_mode_cntl_1_hiz : pso->pa_sc_mode_cntl_1_no_hiz);

    const uint32_t cb_blk[3] = {
        pso->cb_target_mask,
        pso->cb_shader_mask,
        pso->cb_color_control
    };
    emit_ctx_seq(enc, GM_R_028850_CB_TARGET_MASK, cb_blk, 3u);
    if (pso->color_target_count > 0u) {
        emit_ctx_seq(enc, GM_R_028760_SX_MRT0_BLEND_OPT,
                     pso->sx_mrt_blend_opt, pso->color_target_count);
        emit_ctx_seq(enc, GM_R_028780_CB_BLEND0_CONTROL,
                     pso->cb_blend_control, pso->color_target_count);
    }

    /* 4. UConfig registers */
    emit_ucfg_reg(enc, GM_R_03096C_GE_CNTL, pso->ge_cntl);
    emit_ucfg_reg(enc, GM_R_030988_VGT_PRIMITIVEID_EN, pso->vgt_primitiveid_en);
}

static uint32_t loc_bitmask(radv_darwin_user_sgpr_loc_v1 loc) {
    if (loc.sgpr_idx < 0 || loc.num_sgprs == 0u) return 0u;
    uint32_t m = 0u;
    for (uint32_t k = 0u; k < (uint32_t)loc.num_sgprs; ++k) {
        uint32_t idx = (uint32_t)loc.sgpr_idx + k;
        if (idx < RADV_DARWIN_GFX3D_MAX_USER_SGPRS) m |= (1u << idx);
    }
    return m;
}

static uint32_t stage_required_binding_mask(const radv_darwin_gfx3d_stage_sgprs_v1 *locs, bool is_vs) {
    uint32_t req = 0u;
    if (locs->indirect_descriptors.sgpr_idx >= 0) {
        req |= loc_bitmask(locs->indirect_descriptors);
    } else {
        for (uint32_t s = 0u; s < RADV_DARWIN_COMPUTE_MAX_SETS; ++s) {
            if ((locs->descriptor_sets_enabled & (1u << s)) != 0u) {
                req |= loc_bitmask(locs->descriptor_sets[s]);
            }
        }
    }
    req |= loc_bitmask(locs->push_constants);
    req |= loc_bitmask(locs->inline_push_constants);
    req |= loc_bitmask(locs->dynamic_descriptors);
    req |= loc_bitmask(locs->dynamic_descriptors_offset_addr);
    if (is_vs) {
        req |= loc_bitmask(locs->vs_vertex_buffers);
        req |= loc_bitmask(locs->ngg_lds_layout);
        req |= loc_bitmask(locs->ngg_state);
    } else {
        req |= loc_bitmask(locs->ps_state);
    }
    return req;
}

static gm_pm4_status_t flush_dirty_state_and_reserve(gm_pm4_gfx3d_encoder_t *enc,
                                                     uint32_t draw_extra_dw,
                                                     bool is_direct,
                                                     uint32_t base_vertex,
                                                     uint32_t first_instance,
                                                     uint32_t draw_id,
                                                     gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (!enc->has_pending_pso) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }
    if (!enc->has_pending_topology) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }

    const radv_darwin_gfx3d_pso_v1 *pso = &enc->pending_pso;
    uint32_t vgt_pt = 0u, gs_out_prim = 0u;
    if (!map_topology(enc->pending_topology, &vgt_pt, &gs_out_prim)) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }

    /* Fail closed before emitting anything if required stage bindings were never provided. */
    const uint32_t req_vs_mask = stage_required_binding_mask(&pso->vs_sgprs, true);
    const uint32_t req_ps_mask = stage_required_binding_mask(&pso->ps_sgprs, false);
    if ((req_vs_mask & ~enc->pending_vs_ud_mask) != 0u ||
        (req_ps_mask & ~enc->pending_ps_ud_mask) != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_USER_SGPR;
        return GM_PM4_FALLBACK_RADV;
    }

    /* 1. PSO dirty check */
    const bool need_pso = !enc->hw_pso_valid ||
                          (memcmp(&enc->hw_pso, pso, sizeof(*pso)) != 0);

    /* 2. Viewport & PA_CL_CLIP_CNTL dirty check */
    uint32_t vp_dw[8];
    uint32_t db_vp_ctrl = 0u;
    compute_viewport_dwords(&enc->pending_viewport, vp_dw, &db_vp_ctrl);
    const bool need_vp = !enc->hw_viewport_valid ||
                         (memcmp(enc->hw_viewport_dw, vp_dw, sizeof(vp_dw)) != 0) ||
                         (enc->hw_db_viewport_control != db_vp_ctrl);

    uint32_t clip_cntl = pso->pa_cl_clip_cntl;
    if (enc->pending_viewport.disable_depth_clamp) {
        clip_cntl |= GM_PA_CL_CLIP_ZCLIP_NEAR_DISABLE | GM_PA_CL_CLIP_ZCLIP_FAR_DISABLE;
    }
    const bool need_clip_cntl = !enc->hw_pa_cl_clip_cntl_valid ||
                                (enc->hw_pa_cl_clip_cntl != clip_cntl);

    /* 3. Scissor dirty check */
    uint32_t sc_tl = 0u, sc_br = 0u;
    compute_gfx12_scissor_words(&enc->pending_scissor, &sc_tl, &sc_br);
    const bool need_scissor = !enc->hw_scissor_valid ||
                              enc->hw_scissor_tl != sc_tl ||
                              enc->hw_scissor_br != sc_br;

    /* 4. Rasterizer (PA_SU_SC_MODE_CNTL) dirty check */
    uint32_t sc_mode = pso->pa_su_sc_mode_cntl;
    if (enc->has_pending_raster_override) {
        sc_mode &= ~(GM_PA_SU_SC_CULL_FRONT | GM_PA_SU_SC_CULL_BACK | GM_PA_SU_SC_FACE_CW |
                     (0x3u << 3) | (0x7u << GM_PA_SU_SC_POLY_FRONT_SHIFT) |
                     (0x7u << GM_PA_SU_SC_POLY_BACK_SHIFT));
        if (enc->pending_cull == GM_PM4_GFX3D_CULL_FRONT ||
            enc->pending_cull == GM_PM4_GFX3D_CULL_FRONT_AND_BACK) {
            sc_mode |= GM_PA_SU_SC_CULL_FRONT;
        }
        if (enc->pending_cull == GM_PM4_GFX3D_CULL_BACK ||
            enc->pending_cull == GM_PM4_GFX3D_CULL_FRONT_AND_BACK) {
            sc_mode |= GM_PA_SU_SC_CULL_BACK;
        }
        if (enc->pending_front_face == GM_PM4_GFX3D_FRONT_CW) {
            sc_mode |= GM_PA_SU_SC_FACE_CW;
        }
        if (enc->pending_wireframe) {
            sc_mode |= GM_PA_SU_SC_POLY_MODE_DUAL |
                       (GM_PA_SU_SC_POLY_PTYPE_LINES << GM_PA_SU_SC_POLY_FRONT_SHIFT) |
                       (GM_PA_SU_SC_POLY_PTYPE_LINES << GM_PA_SU_SC_POLY_BACK_SHIFT);
        }
    }
    const bool need_raster = !enc->hw_pa_su_sc_mode_cntl_valid ||
                             enc->hw_pa_su_sc_mode_cntl != sc_mode;

    /* 5. Depth/stencil control & stencil ref/masks dirty check */
    const uint32_t db_depth_ctrl = enc->has_pending_ds_override
                                       ? enc->pending_db_depth_control
                                       : pso->db_depth_control;
    const uint32_t db_stencil_ctrl = enc->has_pending_ds_override
                                         ? enc->pending_db_stencil_control
                                         : pso->db_stencil_control;
    const bool need_ds_ctrl = !enc->hw_ds_ctrl_valid ||
                              enc->hw_db_depth_control != db_depth_ctrl ||
                              enc->hw_db_stencil_control != db_stencil_ctrl;

    const uint32_t db_render_override =
        GM_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ |
        (enc->pass_has_stencil ? GM_DB_RENDER_OVERRIDE_FORCE_STENCIL_VALID : 0u);
    const bool need_db_override = enc->pass_has_stencil &&
                                  (!enc->hw_db_render_override_valid ||
                                   enc->hw_db_render_override != db_render_override);

    const bool need_stencil_ref = enc->has_pending_stencil_masks &&
                                  (!enc->hw_stencil_ref_valid ||
                                   enc->hw_stencil_ref != enc->pending_stencil_ref);
    const bool need_stencil_masks = enc->has_pending_stencil_masks &&
                                    (!enc->hw_stencil_masks_valid ||
                                     enc->hw_stencil_read_mask != enc->pending_stencil_read_mask ||
                                     enc->hw_stencil_write_mask != enc->pending_stencil_write_mask);

    /* 6. Blend constants dirty check */
    const bool need_blend_const = enc->has_pending_blend_const &&
                                  (!enc->hw_blend_const_valid ||
                                   memcmp(enc->hw_blend_const_bits,
                                          enc->pending_blend_const_bits,
                                          sizeof(enc->hw_blend_const_bits)) != 0);

    /* 7. Primitive topology dirty check */
    const bool need_topo = !enc->hw_topology_valid ||
                           enc->hw_vgt_prim_type != vgt_pt ||
                           enc->hw_vgt_gs_out_prim != gs_out_prim;

    /* 8. User-data SGPRs (including direct draw base_vertex/start_instance/draw_id) */
    uint32_t vs_ud[RADV_DARWIN_GFX3D_MAX_USER_SGPRS];
    memcpy(vs_ud, enc->pending_vs_ud, sizeof(vs_ud));
    uint32_t vs_mask = enc->pending_vs_ud_mask;

    if (pso->vs_sgprs.ngg_lds_layout.sgpr_idx >= 0) {
        uint32_t idx = (uint32_t)pso->vs_sgprs.ngg_lds_layout.sgpr_idx;
        vs_ud[idx] = pso->vs_ngg_lds_layout_val;
        vs_mask |= (1u << idx);
    }
    if (is_direct && pso->vs_sgprs.vs_base_vertex_start_instance.sgpr_idx >= 0) {
        const uint32_t base_idx = (uint32_t)pso->vs_sgprs.vs_base_vertex_start_instance.sgpr_idx;
        const bool uses_bi = (pso->flags & RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE) != 0u;
        const bool uses_did = (pso->flags & RADV_DARWIN_GFX3D_F_USES_DRAW_ID) != 0u;
        vs_ud[base_idx] = base_vertex;
        vs_mask |= (1u << base_idx);
        if (uses_bi && base_idx + 1u < RADV_DARWIN_GFX3D_MAX_USER_SGPRS) {
            vs_ud[base_idx + 1u] = first_instance;
            vs_mask |= (1u << (base_idx + 1u));
        }
        if (uses_did) {
            const uint32_t did_idx = base_idx + (uses_bi ? 2u : 1u);
            if (did_idx < RADV_DARWIN_GFX3D_MAX_USER_SGPRS) {
                vs_ud[did_idx] = draw_id;
                vs_mask |= (1u << did_idx);
            }
        }
    }

    uint32_t dirty_vs_ud = 0u;
    uint32_t dirty_ps_ud = 0u;
    uint32_t elided_ud = 0u;
    for (uint32_t i = 0u; i < RADV_DARWIN_GFX3D_MAX_USER_SGPRS; ++i) {
        if ((vs_mask & (1u << i)) != 0u) {
            if ((enc->hw_vs_ud_valid_mask & (1u << i)) != 0u && enc->hw_vs_ud[i] == vs_ud[i]) {
                ++elided_ud;
            } else {
                dirty_vs_ud |= (1u << i);
            }
        }
        if ((enc->pending_ps_ud_mask & (1u << i)) != 0u) {
            if ((enc->hw_ps_ud_valid_mask & (1u << i)) != 0u &&
                enc->hw_ps_ud[i] == enc->pending_ps_ud[i]) {
                ++elided_ud;
            } else {
                dirty_ps_ud |= (1u << i);
            }
        }
    }

    /* Atomic reserve for all dirty state + caller draw packet + optional HiZ partial WA BOP. */
    uint32_t need_dw = draw_extra_dw + (enc->pass_hiz_wa_partial ? 8u : 0u);
    if (need_pso)           need_dw += compute_pso_dwords(pso);
    if (need_clip_cntl)     need_dw += 3u;
    if (need_vp)            need_dw += 10u + 3u; /* PA_CL_VPORT_XSCALE*8 (10) + DB_VIEWPORT_CONTROL (3) */
    if (need_scissor)       need_dw += 4u + 4u;  /* GENERIC_SCISSOR (4) + VPORT_SCISSOR_0 (4) */
    if (need_raster)        need_dw += 3u;
    if (need_db_override)   need_dw += 3u;
    if (need_ds_ctrl)       need_dw += 4u;       /* DB_DEPTH_CONTROL + DB_STENCIL_CONTROL (2 contiguous) */
    if (need_stencil_ref)   need_dw += 3u;
    if (need_stencil_masks) need_dw += 4u;       /* READ_MASK + WRITE_MASK (2 contiguous) */
    if (need_blend_const)   need_dw += 6u;       /* CB_BLEND_RED..ALPHA (4 contiguous) */
    if (need_topo)          need_dw += 3u + 3u;  /* VGT_PRIMITIVE_TYPE (3) + VGT_GS_OUT_PRIM_TYPE (3) */
    need_dw += user_data_run_dwords(dirty_vs_ud);
    need_dw += user_data_run_dwords(dirty_ps_ud);

    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    /* Emit only dirty state groups; increment elision counters for unchanged groups. */
    if (need_pso) {
        emit_pso_state(enc, pso);
        enc->hw_pso = *pso;
        enc->hw_pso_valid = true;
    } else {
        ++enc->pso_elisions;
    }

    if (need_clip_cntl) {
        emit_ctx_reg(enc, GM_R_028810_PA_CL_CLIP_CNTL, clip_cntl);
        enc->hw_pa_cl_clip_cntl = clip_cntl;
        enc->hw_pa_cl_clip_cntl_valid = true;
    }

    if (need_vp) {
        emit_ctx_seq(enc, GM_R_02843C_PA_CL_VPORT_XSCALE, vp_dw, 8u);
        emit_ctx_reg(enc, GM_R_028064_DB_VIEWPORT_CONTROL, db_vp_ctrl);
        memcpy(enc->hw_viewport_dw, vp_dw, sizeof(vp_dw));
        enc->hw_db_viewport_control = db_vp_ctrl;
        enc->hw_viewport_valid = true;
    } else {
        ++enc->viewport_elisions;
    }

    if (need_scissor) {
        const uint32_t sc_pair[2] = { sc_tl, sc_br };
        emit_ctx_seq(enc, GM_R_028240_PA_SC_GENERIC_SCISSOR_TL, sc_pair, 2u);
        emit_ctx_seq(enc, GM_R_028250_PA_SC_VPORT_SCISSOR_0_TL, sc_pair, 2u);
        enc->hw_scissor_tl = sc_tl;
        enc->hw_scissor_br = sc_br;
        enc->hw_scissor_valid = true;
    } else {
        ++enc->scissor_elisions;
    }

    if (need_raster) {
        emit_ctx_reg(enc, GM_R_02881C_PA_SU_SC_MODE_CNTL, sc_mode);
        enc->hw_pa_su_sc_mode_cntl = sc_mode;
        enc->hw_pa_su_sc_mode_cntl_valid = true;
    } else {
        ++enc->raster_elisions;
    }

    if (need_db_override) {
        emit_ctx_reg(enc, GM_R_02800C_DB_RENDER_OVERRIDE, db_render_override);
        enc->hw_db_render_override = db_render_override;
        enc->hw_db_render_override_valid = true;
    }

    if (need_ds_ctrl) {
        const uint32_t ds_pair[2] = { db_depth_ctrl, db_stencil_ctrl };
        emit_ctx_seq(enc, GM_R_028070_DB_DEPTH_CONTROL, ds_pair, 2u);
        enc->hw_db_depth_control = db_depth_ctrl;
        enc->hw_db_stencil_control = db_stencil_ctrl;
        enc->hw_ds_ctrl_valid = true;
    } else {
        ++enc->depth_stencil_elisions;
    }

    if (enc->has_pending_stencil_masks) {
        if (need_stencil_ref) {
            emit_ctx_reg(enc, GM_R_028088_DB_STENCIL_REF, enc->pending_stencil_ref);
            enc->hw_stencil_ref = enc->pending_stencil_ref;
            enc->hw_stencil_ref_valid = true;
        }
        if (need_stencil_masks) {
            const uint32_t mask_pair[2] = {
                enc->pending_stencil_read_mask,
                enc->pending_stencil_write_mask
            };
            emit_ctx_seq(enc, GM_R_028090_DB_STENCIL_READ_MASK, mask_pair, 2u);
            enc->hw_stencil_read_mask = enc->pending_stencil_read_mask;
            enc->hw_stencil_write_mask = enc->pending_stencil_write_mask;
            enc->hw_stencil_masks_valid = true;
        }
        if (!need_stencil_ref && !need_stencil_masks) {
            ++enc->stencil_elisions;
        }
    }

    if (enc->has_pending_blend_const) {
        if (need_blend_const) {
            emit_ctx_seq(enc, GM_R_028414_CB_BLEND_RED, enc->pending_blend_const_bits, 4u);
            memcpy(enc->hw_blend_const_bits, enc->pending_blend_const_bits,
                   sizeof(enc->hw_blend_const_bits));
            enc->hw_blend_const_valid = true;
        } else {
            ++enc->blend_const_elisions;
        }
    }

    if (need_topo) {
        emit_ucfg_reg_index(enc, GM_R_030908_VGT_PRIMITIVE_TYPE,
                            GM_UCFG_REG_IDX_PRIM_TYPE, vgt_pt);
        emit_ucfg_reg(enc, GM_R_030998_VGT_GS_OUT_PRIM_TYPE, gs_out_prim);
        enc->hw_vgt_prim_type = vgt_pt;
        enc->hw_vgt_gs_out_prim = gs_out_prim;
        enc->hw_topology_valid = true;
    } else {
        ++enc->topology_elisions;
    }

    emit_user_data_runs(enc, GM_R_00B230_SPI_SHADER_USER_DATA_GS_0,
                        vs_ud, dirty_vs_ud, enc->hw_vs_ud, &enc->hw_vs_ud_valid_mask);
    emit_user_data_runs(enc, GM_R_00B030_SPI_SHADER_USER_DATA_PS_0,
                        enc->pending_ps_ud, dirty_ps_ud, enc->hw_ps_ud, &enc->hw_ps_ud_valid_mask);
    enc->binding_sgpr_elisions += elided_ud;

    return GM_PM4_OK;
}

static void emit_gfx12_hiz_wa_if_needed(gm_pm4_gfx3d_encoder_t *enc) {
    if (!enc->pass_hiz_wa_partial) return;
    /* GFX12 HiZ partial workaround: BOP RELEASE_MEM with DATA_SEL=0 (no write). */
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_RELEASE_MEM, 6u));
    emit_dw(enc, GM_GFX12_EVENT_BOTTOM_OF_PIPE_TS | (GM_GFX12_EVENT_INDEX_TS_FENCE << 8));
    emit_dw(enc, 0u);
    emit_dw(enc, 0u);
    emit_dw(enc, 0u);
    emit_dw(enc, 0u);
    emit_dw(enc, 0u);
    emit_dw(enc, 0u);
    enc->emitted_hiz_wa_bop = true;
}

/* ---- Draw emitters ---- */

gm_pm4_status_t gm_pm4_gfx3d_draw(gm_pm4_gfx3d_encoder_t *enc,
                                  uint32_t vertex_count,
                                  uint32_t instance_count,
                                  uint32_t first_vertex,
                                  uint32_t first_instance,
                                  gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (vertex_count == 0u || instance_count == 0u) return GM_PM4_OK;

    const bool need_num_inst = !enc->hw_num_instances_valid ||
                               enc->hw_num_instances != instance_count;
    const uint32_t draw_dw = (need_num_inst ? 2u : 0u) + 3u; /* NUM_INSTANCES (2) + DRAW_INDEX_AUTO (3) */

    gm_pm4_status_t st = flush_dirty_state_and_reserve(
        enc, draw_dw, true, first_vertex, first_instance, 0u, out_reason);
    if (st != GM_PM4_OK) return st;

    if (need_num_inst) {
        emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_NUM_INSTANCES, 0u));
        emit_dw(enc, instance_count);
        enc->hw_num_instances = instance_count;
        enc->hw_num_instances_valid = true;
    } else {
        ++enc->num_instances_elisions;
    }

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_DRAW_INDEX_AUTO, 1u));
    emit_dw(enc, vertex_count);
    emit_dw(enc, GM_DI_SRC_SEL_AUTO_INDEX);
    /* DRAW_INDEX_AUTO clobbers VGT_INDEX_TYPE on GFX7+. */
    enc->hw_index_type_valid = false;

    emit_gfx12_hiz_wa_if_needed(enc);
    ++enc->draws_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_draw_indexed(gm_pm4_gfx3d_encoder_t *enc,
                                          uint64_t index_va,
                                          uint32_t max_index_count,
                                          gm_pm4_gfx3d_index_type_t index_type,
                                          uint32_t index_count,
                                          uint32_t instance_count,
                                          int32_t  vertex_offset,
                                          uint32_t first_instance,
                                          gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (index_type != GM_PM4_GFX3D_INDEX_UINT16 && index_type != GM_PM4_GFX3D_INDEX_UINT32) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    const uint64_t align_mask = (index_type == GM_PM4_GFX3D_INDEX_UINT32) ? 3ull : 1ull;
    if (index_va == 0ull || (index_va & align_mask) != 0ull || !va_is_canonical_48(index_va)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (index_count == 0u || instance_count == 0u) return GM_PM4_OK;

    const uint32_t hw_idx_type = (index_type == GM_PM4_GFX3D_INDEX_UINT32)
                                     ? GM_VGT_INDEX_32
                                     : GM_VGT_INDEX_16;
    const bool need_idx_type = !enc->hw_index_type_valid || enc->hw_index_type != hw_idx_type;
    const bool need_num_inst = !enc->hw_num_instances_valid ||
                               enc->hw_num_instances != instance_count;
    const uint32_t draw_dw = (need_idx_type ? 3u : 0u) +
                             (need_num_inst ? 2u : 0u) +
                             6u; /* DRAW_INDEX_2 (6) */

    gm_pm4_status_t st = flush_dirty_state_and_reserve(
        enc, draw_dw, true, (uint32_t)vertex_offset, first_instance, 0u, out_reason);
    if (st != GM_PM4_OK) return st;

    if (need_idx_type) {
        emit_ucfg_reg_index(enc, GM_R_03090C_VGT_INDEX_TYPE,
                            GM_UCFG_REG_IDX_INDEX_TYPE, hw_idx_type);
        enc->hw_index_type = hw_idx_type;
        enc->hw_index_type_valid = true;
    } else {
        ++enc->index_type_elisions;
    }

    if (need_num_inst) {
        emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_NUM_INSTANCES, 0u));
        emit_dw(enc, instance_count);
        enc->hw_num_instances = instance_count;
        enc->hw_num_instances_valid = true;
    } else {
        ++enc->num_instances_elisions;
    }

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_DRAW_INDEX_2, 4u));
    emit_dw(enc, max_index_count);
    emit_dw(enc, (uint32_t)(index_va & 0xFFFFFFFFull));
    emit_dw(enc, (uint32_t)(index_va >> 32));
    emit_dw(enc, index_count);
    emit_dw(enc, GM_DI_SRC_SEL_DMA);

    emit_gfx12_hiz_wa_if_needed(enc);
    ++enc->draws_emitted;
    ++enc->indexed_draws_emitted;
    return GM_PM4_OK;
}

static gm_pm4_status_t compute_indirect_sgpr_regs(const radv_darwin_gfx3d_pso_v1 *pso,
                                                  uint32_t *out_vtx_off_reg,
                                                  uint32_t *out_start_inst_reg,
                                                  uint32_t *out_draw_id_reg,
                                                  bool *out_draw_id_en,
                                                  uint32_t *out_clobber_mask,
                                                  gm_pm4_fallback_reason_t *out_reason) {
    const radv_darwin_user_sgpr_loc_v1 loc = pso->vs_sgprs.vs_base_vertex_start_instance;
    if (loc.sgpr_idx < 0 || loc.num_sgprs == 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_UNSUPPORTED_STATE;
        return GM_PM4_FALLBACK_RADV;
    }
    const uint32_t base_idx = (uint32_t)loc.sgpr_idx;
    const uint32_t base_reg = GM_R_00B230_SPI_SHADER_USER_DATA_GS_0 + base_idx * 4u;
    const bool uses_bi = (pso->flags & RADV_DARWIN_GFX3D_F_USES_BASE_INSTANCE) != 0u;
    const bool uses_did = (pso->flags & RADV_DARWIN_GFX3D_F_USES_DRAW_ID) != 0u;

    *out_vtx_off_reg = gm_gfx12_sh_reg_off(base_reg);
    *out_start_inst_reg = uses_bi ? gm_gfx12_sh_reg_off(base_reg + 4u) : 0u;
    *out_draw_id_reg = uses_did ? gm_gfx12_sh_reg_off(base_reg + (uses_bi ? 8u : 4u)) : 0u;
    *out_draw_id_en = uses_did;

    uint32_t clobber = (1u << base_idx);
    if (uses_bi && base_idx + 1u < RADV_DARWIN_GFX3D_MAX_USER_SGPRS) {
        clobber |= (1u << (base_idx + 1u));
    }
    if (uses_did) {
        uint32_t did_idx = base_idx + (uses_bi ? 2u : 1u);
        if (did_idx < RADV_DARWIN_GFX3D_MAX_USER_SGPRS) clobber |= (1u << did_idx);
    }
    *out_clobber_mask = clobber;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_draw_indirect(gm_pm4_gfx3d_encoder_t *enc,
                                           uint64_t indirect_va,
                                           uint32_t draw_count,
                                           uint32_t stride,
                                           uint64_t count_va,
                                           gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (indirect_va == 0ull || (indirect_va & 3ull) != 0ull || !va_is_canonical_48(indirect_va)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (count_va != 0ull && ((count_va & 3ull) != 0ull || !va_is_canonical_48(count_va))) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (draw_count == 0u) return GM_PM4_OK;
    if (stride == 0u) stride = 16u;
    if (draw_count > 1u && ((stride & 3u) != 0u || stride < 16u)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!enc->has_pending_pso) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }

    uint32_t vtx_off_reg = 0u, start_inst_reg = 0u, draw_id_reg = 0u, clobber_mask = 0u;
    bool draw_id_en = false;
    gm_pm4_status_t st = compute_indirect_sgpr_regs(&enc->pending_pso,
                                                    &vtx_off_reg, &start_inst_reg,
                                                    &draw_id_reg, &draw_id_en,
                                                    &clobber_mask, out_reason);
    if (st != GM_PM4_OK) return st;

    /* SET_BASE (4) + DRAW_INDIRECT_MULTI (10) = 14 */
    st = flush_dirty_state_and_reserve(enc, 14u, false, 0u, 0u, 0u, out_reason);
    if (st != GM_PM4_OK) return st;

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_SET_BASE, 2u));
    emit_dw(enc, 1u);
    emit_dw(enc, (uint32_t)(indirect_va & 0xFFFFFFFFull));
    emit_dw(enc, (uint32_t)(indirect_va >> 32));

    uint32_t ctrl = draw_id_reg;
    if (draw_id_en) ctrl |= GM_DIM_DRAW_INDEX_ENABLE;
    if (count_va != 0ull) ctrl |= GM_DIM_COUNT_INDIRECT_ENABLE;

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_DRAW_INDIRECT_MULTI, 8u));
    emit_dw(enc, 0u);
    emit_dw(enc, vtx_off_reg);
    emit_dw(enc, start_inst_reg);
    emit_dw(enc, ctrl);
    emit_dw(enc, draw_count);
    emit_dw(enc, (uint32_t)(count_va & 0xFFFFFFFFull));
    emit_dw(enc, (uint32_t)(count_va >> 32));
    emit_dw(enc, stride);
    emit_dw(enc, GM_DI_SRC_SEL_AUTO_INDEX);

    enc->hw_num_instances_valid = false;
    enc->hw_index_type_valid = false;
    enc->hw_vs_ud_valid_mask &= ~clobber_mask;

    emit_gfx12_hiz_wa_if_needed(enc);
    ++enc->draws_emitted;
    ++enc->indirect_draws_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_draw_indexed_indirect(gm_pm4_gfx3d_encoder_t *enc,
                                                   uint64_t index_va,
                                                   uint32_t max_index_count,
                                                   gm_pm4_gfx3d_index_type_t index_type,
                                                   uint64_t indirect_va,
                                                   uint32_t draw_count,
                                                   uint32_t stride,
                                                   uint64_t count_va,
                                                   gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (index_type != GM_PM4_GFX3D_INDEX_UINT16 && index_type != GM_PM4_GFX3D_INDEX_UINT32) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    const uint64_t align_mask = (index_type == GM_PM4_GFX3D_INDEX_UINT32) ? 3ull : 1ull;
    if (index_va == 0ull || (index_va & align_mask) != 0ull || !va_is_canonical_48(index_va)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (indirect_va == 0ull || (indirect_va & 3ull) != 0ull || !va_is_canonical_48(indirect_va)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (count_va != 0ull && ((count_va & 3ull) != 0ull || !va_is_canonical_48(count_va))) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (draw_count == 0u) return GM_PM4_OK;
    if (stride == 0u) stride = 20u;
    if (draw_count > 1u && ((stride & 3u) != 0u || stride < 20u)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!enc->has_pending_pso) {
        if (out_reason) *out_reason = GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE;
        return GM_PM4_FALLBACK_RADV;
    }

    uint32_t vtx_off_reg = 0u, start_inst_reg = 0u, draw_id_reg = 0u, clobber_mask = 0u;
    bool draw_id_en = false;
    gm_pm4_status_t st = compute_indirect_sgpr_regs(&enc->pending_pso,
                                                    &vtx_off_reg, &start_inst_reg,
                                                    &draw_id_reg, &draw_id_en,
                                                    &clobber_mask, out_reason);
    if (st != GM_PM4_OK) return st;

    const uint32_t hw_idx_type = (index_type == GM_PM4_GFX3D_INDEX_UINT32)
                                     ? GM_VGT_INDEX_32
                                     : GM_VGT_INDEX_16;
    const bool need_idx_type = !enc->hw_index_type_valid || enc->hw_index_type != hw_idx_type;
    /* VGT_INDEX_TYPE (0 or 3) + INDEX_BASE (3) + INDEX_BUFFER_SIZE (2) +
     * SET_BASE (4) + DRAW_INDEX_INDIRECT_MULTI (10) */
    const uint32_t draw_dw = (need_idx_type ? 3u : 0u) + 3u + 2u + 4u + 10u;

    st = flush_dirty_state_and_reserve(enc, draw_dw, false, 0u, 0u, 0u, out_reason);
    if (st != GM_PM4_OK) return st;

    if (need_idx_type) {
        emit_ucfg_reg_index(enc, GM_R_03090C_VGT_INDEX_TYPE,
                            GM_UCFG_REG_IDX_INDEX_TYPE, hw_idx_type);
        enc->hw_index_type = hw_idx_type;
        enc->hw_index_type_valid = true;
    } else {
        ++enc->index_type_elisions;
    }

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_INDEX_BASE, 1u));
    emit_dw(enc, (uint32_t)(index_va & 0xFFFFFFFFull));
    emit_dw(enc, (uint32_t)(index_va >> 32));

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_INDEX_BUFFER_SIZE, 0u));
    emit_dw(enc, max_index_count);

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_SET_BASE, 2u));
    emit_dw(enc, 1u);
    emit_dw(enc, (uint32_t)(indirect_va & 0xFFFFFFFFull));
    emit_dw(enc, (uint32_t)(indirect_va >> 32));

    uint32_t ctrl = draw_id_reg;
    if (draw_id_en) ctrl |= GM_DIM_DRAW_INDEX_ENABLE;
    if (count_va != 0ull) ctrl |= GM_DIM_COUNT_INDIRECT_ENABLE;

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_DRAW_INDEX_INDIRECT_MULTI, 8u));
    emit_dw(enc, 0u);
    emit_dw(enc, vtx_off_reg);
    emit_dw(enc, start_inst_reg);
    emit_dw(enc, ctrl);
    emit_dw(enc, draw_count);
    emit_dw(enc, (uint32_t)(count_va & 0xFFFFFFFFull));
    emit_dw(enc, (uint32_t)(count_va >> 32));
    emit_dw(enc, stride);
    emit_dw(enc, GM_DI_SRC_SEL_DMA);

    enc->hw_num_instances_valid = false;
    enc->hw_vs_ud_valid_mask &= ~clobber_mask;

    emit_gfx12_hiz_wa_if_needed(enc);
    ++enc->draws_emitted;
    ++enc->indexed_draws_emitted;
    ++enc->indirect_draws_emitted;
    return GM_PM4_OK;
}

/* ---- Mid-CB PM4 -> RADV handoff barrier & pass end ---- */

gm_pm4_status_t gm_pm4_gfx3d_emit_radv_handoff_barrier(gm_pm4_gfx3d_encoder_t *enc) {
    if (!enc) return GM_PM4_ERR_INVALID_ARG;
    /* VGT_FLUSH (2) + PS_PARTIAL_FLUSH (2) + DB_CACHE_FLUSH_AND_INV (2) +
     * CACHE_FLUSH_AND_INV (2) + ACQUIRE_MEM (8) + PFP_SYNC_ME (2) + CLEAR_STATE (2) = 20 */
    gm_pm4_status_t st = ib_reserve(enc, 20u);
    if (st != GM_PM4_OK) return st;

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u));
    emit_dw(enc, GM_GFX12_EVENT_WORD_VGT_FLUSH);
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u));
    emit_dw(enc, GM_GFX12_EVENT_WORD_PS_PARTIAL_FLUSH);
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u));
    emit_dw(enc, GM_GFX12_EVENT_WORD_DB_CACHE_FLUSH_AND_INV);
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u));
    emit_dw(enc, GM_GFX12_EVENT_WORD_CACHE_FLUSH_AND_INV);

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_ACQUIRE_MEM, 6u));
    emit_dw(enc, 0u);
    emit_dw(enc, 0xFFFFFFFFu);
    emit_dw(enc, 0x00FFFFFFu);
    emit_dw(enc, 0u);
    emit_dw(enc, 0u);
    emit_dw(enc, 10u);
    emit_dw(enc, GM_GCR_CNTL_DEVICE_FULL);

    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_PFP_SYNC_ME, 0u));
    emit_dw(enc, 0u);
    emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_CLEAR_STATE, 0u));
    emit_dw(enc, 0u);

    enc->emitted_radv_handoff_barrier = true;

    /* Reset shadowed hardware state after CLEAR_STATE. */
    enc->hw_pso_valid = false;
    enc->hw_pa_cl_clip_cntl_valid = false;
    enc->hw_viewport_valid = false;
    enc->hw_scissor_valid = false;
    enc->hw_pa_su_sc_mode_cntl_valid = false;
    enc->hw_ds_ctrl_valid = false;
    enc->hw_db_render_override_valid = false;
    enc->hw_stencil_ref_valid = false;
    enc->hw_stencil_masks_valid = false;
    enc->hw_blend_const_valid = false;
    enc->hw_topology_valid = false;
    enc->hw_vs_ud_valid_mask = 0u;
    enc->hw_ps_ud_valid_mask = 0u;
    enc->hw_num_instances_valid = false;
    enc->hw_index_type_valid = false;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_end_pass(gm_pm4_gfx3d_encoder_t *enc,
                                      bool emit_fence,
                                      uint64_t fence_gpu_va,
                                      uint64_t timeline_value,
                                      bool fence_interrupt,
                                      gm_pm4_gfx3d_build_result_t *out_result) {
    if (out_result) memset(out_result, 0, sizeof(*out_result));
    if (!enc || !enc->pass_active || enc->pass_ended) return GM_PM4_ERR_INVALID_ARG;
    if (emit_fence &&
        (fence_gpu_va == 0ull || (fence_gpu_va & 7ull) != 0ull || !va_is_canonical_48(fence_gpu_va))) {
        return GM_PM4_ERR_INVALID_ARG;
    }

    const uint32_t body_dw = 20u + (emit_fence ? 8u : 0u);
    const uint32_t pad = (8u - ((enc->len_dw + body_dw) & 7u)) & 7u;
    gm_pm4_status_t st = ib_reserve(enc, body_dw + pad);
    if (st != GM_PM4_OK) return st;

    st = gm_pm4_gfx3d_emit_radv_handoff_barrier(enc);
    if (st != GM_PM4_OK) return st;

    if (emit_fence) {
        emit_dw(enc, gm_pm4_pkt3(GM_PM4_OP_RELEASE_MEM, 6u));
        emit_dw(enc, gm_pm4_release_mem_dw1(GM_GFX12_EVENT_CACHE_FLUSH_AND_INV_TS, true));
        emit_dw(enc, gm_pm4_release_mem_dw2(
            GM_RM_DATA_SEL_64BIT,
            fence_interrupt ? GM_RM_INT_SEL_SEND_INT : GM_RM_INT_SEL_NONE));
        emit_dw(enc, (uint32_t)(fence_gpu_va & 0xFFFFFFF8ull));
        emit_dw(enc, (uint32_t)(fence_gpu_va >> 32));
        emit_dw(enc, (uint32_t)(timeline_value & 0xFFFFFFFFull));
        emit_dw(enc, (uint32_t)(timeline_value >> 32));
        emit_dw(enc, 0u);
    }

    for (uint32_t i = 0u; i < pad; ++i) emit_dw(enc, GM_PM4_PKT3_NOP1);

    enc->pass_active = false;
    enc->pass_ended = true;

    if (out_result) {
        out_result->len_dw = enc->len_dw;
        out_result->draws_emitted = enc->draws_emitted;
        out_result->indexed_draws_emitted = enc->indexed_draws_emitted;
        out_result->indirect_draws_emitted = enc->indirect_draws_emitted;
        out_result->pso_elisions = enc->pso_elisions;
        out_result->viewport_elisions = enc->viewport_elisions;
        out_result->scissor_elisions = enc->scissor_elisions;
        out_result->raster_elisions = enc->raster_elisions;
        out_result->stencil_elisions = enc->stencil_elisions;
        out_result->depth_stencil_elisions = enc->depth_stencil_elisions;
        out_result->blend_const_elisions = enc->blend_const_elisions;
        out_result->topology_elisions = enc->topology_elisions;
        out_result->binding_sgpr_elisions = enc->binding_sgpr_elisions;
        out_result->num_instances_elisions = enc->num_instances_elisions;
        out_result->index_type_elisions = enc->index_type_elisions;
        out_result->hw_ip_type = RDNA4N_HW_IP_GFX;
        out_result->emitted_clear_state = enc->emitted_clear_state;
        out_result->emitted_radv_handoff_barrier = enc->emitted_radv_handoff_barrier;
        out_result->emitted_hiz_wa_bop = enc->emitted_hiz_wa_bop;
        out_result->needs_radv_full_state_reemit = true;
    }
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_gfx3d_frame_submit(const gm_pm4_gfx3d_build_result_t *built,
                                          uint32_t ctx_id,
                                          uint64_t ib_gpu_va,
                                          bool has_fence,
                                          uint32_t fence_handle,
                                          uint32_t fence_offset,
                                          gm_pm4_gfx3d_submit_frame_t *out_frame) {
    if (!built || !out_frame || built->len_dw == 0u ||
        built->len_dw > GM_GFX12_MAX_IB_DWORDS ||
        built->hw_ip_type != RDNA4N_HW_IP_GFX) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (ctx_id == 0u || ib_gpu_va == 0ull || (ib_gpu_va & 3ull) != 0ull ||
        !va_is_canonical_48(ib_gpu_va)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (has_fence && (fence_handle == 0u || (fence_offset & 7ull) != 0ull)) {
        return GM_PM4_ERR_INVALID_ARG;
    }

    memset(out_frame, 0, sizeof(*out_frame));
    out_frame->hdr.abi          = RDNA4N_ABI_VERSION;
    out_frame->hdr.ctx_id       = ctx_id;
    out_frame->hdr.num_ibs      = 1u;
    out_frame->hdr.flags        = has_fence ? RDNA4N_CS_HAS_FENCE : 0u;
    out_frame->hdr.fence_handle = has_fence ? fence_handle : 0u;
    out_frame->hdr.fence_offset = has_fence ? fence_offset : 0u;
    out_frame->hdr.reserved     = 0ull;

    out_frame->ib._pad        = 0u;
    out_frame->ib.flags       = RDNA4N_IB_FLAG_EMIT_MEM_SYNC;
    out_frame->ib.va_start    = ib_gpu_va;
    out_frame->ib.ib_bytes    = built->len_dw * 4u;
    out_frame->ib.ip_type     = RDNA4N_HW_IP_GFX;
    out_frame->ib.ip_instance = 0u;
    out_frame->ib.ring        = 0u;
    return GM_PM4_OK;
}
