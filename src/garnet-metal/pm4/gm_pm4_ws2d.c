/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_ws2d.c - WindowServer Dedicated Native 2D Composite PM4 Fast-Path.
 */
#include "gm_pm4_ws2d.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Matches src/garnet/src/amd/sdma_gcr.h (RDNA4_SDMA_GCR_CNTL = 0xC3A1). */
#define GM_PM4_WS2D_SDMA_GCR_CNTL 0x0000C3A1u

static bool ws_str_eq_nocase(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool gm_pm4_ws2d_runtime_enabled(const char *global_env_override,
                                 const char *ws_env_override,
                                 gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!gm_pm4_runtime_enabled(global_env_override)) {
        if (out_reason) *out_reason = GM_PM4_FB_KILL_SWITCH;
        return false;
    }
    const char *ws_val = ws_env_override ? ws_env_override : getenv("GARNET_NATIVE_PM4_WS");
    if (!ws_val || ws_val[0] == '\0') {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_OPT_IN_REQUIRED;
        return false;
    }
    if (strcmp(ws_val, "1") == 0 ||
        ws_str_eq_nocase(ws_val, "true") ||
        ws_str_eq_nocase(ws_val, "on") ||
        ws_str_eq_nocase(ws_val, "yes")) {
        return true;
    }
    if (out_reason) *out_reason = GM_PM4_FB_WS2D_OPT_IN_REQUIRED;
    return false;
}

static bool va_is_canonical_48(uint64_t va) {
    uint64_t hi = va >> 47;
    return hi == 0ull || hi == 0x1FFFFull;
}

static bool float_near(float a, float b) {
    return fabsf(a - b) <= 1e-6f;
}

static bool matrix_is_pure_affine(const gm_pm4_ws2d_matrix_t *m) {
    if (!m) return false;
    if (!isfinite(m->a) || !isfinite(m->b) || !isfinite(m->tx) ||
        !isfinite(m->c) || !isfinite(m->d) || !isfinite(m->ty) ||
        !isfinite(m->px) || !isfinite(m->py) || !isfinite(m->pw)) {
        return false;
    }
    return float_near(m->px, 0.0f) &&
           float_near(m->py, 0.0f) &&
           float_near(m->pw, 1.0f);
}

static bool matrix_is_identity(const gm_pm4_ws2d_matrix_t *m) {
    return matrix_is_pure_affine(m) &&
           float_near(m->a, 1.0f) && float_near(m->b, 0.0f) && float_near(m->tx, 0.0f) &&
           float_near(m->c, 0.0f) && float_near(m->d, 1.0f) && float_near(m->ty, 0.0f);
}

bool gm_pm4_ws2d_format_supported(uint32_t mtl_format) {
    switch (mtl_format) {
        case GM_MTL_FMT_RGBA8_UNORM:
        case GM_MTL_FMT_RGBA8_SRGB:
        case GM_MTL_FMT_BGRA8_UNORM:
        case GM_MTL_FMT_BGRA8_SRGB:
        case GM_MTL_FMT_RGB10A2_UNORM:
        case GM_MTL_FMT_BGR10A2_UNORM:
        case GM_MTL_FMT_RGBA16_FLOAT:
            return true;
        default:
            return false;
    }
}

bool gm_pm4_ws2d_encode_cb_info(uint32_t mtl_format, bool linear, uint32_t *out_cb_info) {
    if (!out_cb_info) return false;
    uint32_t fmt = 0u;
    uint32_t num = 0u;
    uint32_t swap = 0u;
    uint32_t extra = (1u << 15); /* BLEND_CLAMP for UNORM/sRGB */

    switch (mtl_format) {
        case GM_MTL_FMT_RGBA8_UNORM:
            fmt = GM_CB_FMT_8_8_8_8; num = GM_CB_NUM_UNORM; swap = GM_CB_SWAP_STD;
            break;
        case GM_MTL_FMT_RGBA8_SRGB:
            fmt = GM_CB_FMT_8_8_8_8; num = GM_CB_NUM_SRGB; swap = GM_CB_SWAP_STD;
            break;
        case GM_MTL_FMT_BGRA8_UNORM:
            fmt = GM_CB_FMT_8_8_8_8; num = GM_CB_NUM_UNORM; swap = GM_CB_SWAP_ALT;
            break;
        case GM_MTL_FMT_BGRA8_SRGB:
            fmt = GM_CB_FMT_8_8_8_8; num = GM_CB_NUM_SRGB; swap = GM_CB_SWAP_ALT;
            break;
        case GM_MTL_FMT_RGB10A2_UNORM:
            fmt = GM_CB_FMT_2_10_10_10; num = GM_CB_NUM_UNORM; swap = GM_CB_SWAP_STD;
            break;
        case GM_MTL_FMT_BGR10A2_UNORM:
            fmt = GM_CB_FMT_2_10_10_10; num = GM_CB_NUM_UNORM; swap = GM_CB_SWAP_ALT;
            break;
        case GM_MTL_FMT_RGBA16_FLOAT:
            fmt = GM_CB_FMT_16_16_16_16; num = GM_CB_NUM_FLOAT; swap = GM_CB_SWAP_STD;
            extra = (1u << 17); /* SIMPLE_FLOAT */
            break;
        default:
            return false;
    }

    *out_cb_info = (fmt & 0x1Fu) |
                   (linear ? (1u << 7) : 0u) |
                   ((num & 0x7u) << 8) |
                   ((swap & 0x3u) << 11) |
                   extra;
    return true;
}

static uint32_t encode_ws2d_blend(gm_pm4_ws2d_blend_t blend) {
    switch (blend) {
        case GM_PM4_WS2D_BLEND_OPAQUE:
            return gm_gfx12_cb_blend_control(false, 0u, 0u, 0u, 0u);
        case GM_PM4_WS2D_BLEND_PREMUL_SRC_OVER:
            return gm_gfx12_cb_blend_control(true,
                                             GM_BLEND_ONE, GM_BLEND_ONE_MINUS_SRC_ALPHA,
                                             GM_BLEND_ONE, GM_BLEND_ONE_MINUS_SRC_ALPHA);
        case GM_PM4_WS2D_BLEND_SRC_OVER:
            return gm_gfx12_cb_blend_control(true,
                                             GM_BLEND_SRC_ALPHA, GM_BLEND_ONE_MINUS_SRC_ALPHA,
                                             GM_BLEND_ONE, GM_BLEND_ONE_MINUS_SRC_ALPHA);
        default:
            return 0u;
    }
}

/* ---- Strict per-pass eligibility classifier ---- */
gm_pm4_status_t gm_pm4_ws2d_can_handle(const gm_pm4_ws2d_pass_desc_t *pass,
                                       gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!pass) {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!gm_pm4_ws2d_runtime_enabled(pass->env_override, pass->ws_env_override, out_reason)) {
        return GM_PM4_FALLBACK_RADV;
    }
    if (!gm_pm4_gc_is_gfx12(pass->gc_version)) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->has_depth_stencil) {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_DEPTH_STENCIL;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->color_target_count != 1u || pass->sample_count != 1u) {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_MSAA_OR_MRT;
        return GM_PM4_FALLBACK_RADV;
    }
    if (!gm_pm4_ws2d_format_supported(pass->dst_mtl_format)) {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_FORMAT;
        return GM_PM4_FALLBACK_RADV;
    }
    if (pass->dst_width == 0u || pass->dst_height == 0u ||
        pass->dst_width > 16384u || pass->dst_height > 16384u ||
        pass->dst_gpu_va == 0ull || (pass->dst_gpu_va & 255ull) != 0ull ||
        !va_is_canonical_48(pass->dst_gpu_va)) {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
        return GM_PM4_FALLBACK_RADV;
    }
    if (!pass->layers || pass->layer_count == 0u || pass->layer_count > GM_PM4_WS2D_MAX_LAYERS) {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
        return GM_PM4_FALLBACK_RADV;
    }

    if (pass->mode == GM_PM4_WS2D_MODE_GFX_KGQ) {
        if (!pass->vs_shader || !pass->vs_shader->valid ||
            !pass->ps_shader || !pass->ps_shader->valid ||
            pass->vs_shader->meta.stage != GM_PM4_STAGE_VS ||
            pass->ps_shader->meta.stage != GM_PM4_STAGE_PS ||
            pass->vs_shader->meta.gc_version != pass->gc_version ||
            pass->ps_shader->meta.gc_version != pass->gc_version) {
            if (out_reason) *out_reason = GM_PM4_FB_UNCACHED_SHADER;
            return GM_PM4_FALLBACK_RADV;
        }
    } else if (pass->mode == GM_PM4_WS2D_MODE_COMPUTE_2D) {
        if (!pass->compute_shader || !pass->compute_shader->valid ||
            pass->compute_shader->meta.stage != GM_PM4_STAGE_COMPUTE ||
            pass->compute_shader->meta.gc_version != pass->gc_version) {
            if (out_reason) *out_reason = GM_PM4_FB_UNCACHED_SHADER;
            return GM_PM4_FALLBACK_RADV;
        }
        if ((pass->compute_shader->meta.rsrc2 & GM_GFX12_RSRC2_SCRATCH_EN) != 0u) {
            if (out_reason) *out_reason = GM_PM4_FB_SCRATCH_REQUIRED;
            return GM_PM4_FALLBACK_RADV;
        }
    } else {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
        return GM_PM4_FALLBACK_RADV;
    }

    for (uint32_t i = 0u; i < pass->layer_count; ++i) {
        const gm_pm4_ws2d_layer_t *l = &pass->layers[i];
        if (l->filter != GM_PM4_WS2D_FILTER_NONE) {
            if (out_reason) *out_reason = GM_PM4_FB_WS2D_COMPLEX_FILTER;
            return GM_PM4_FALLBACK_RADV;
        }
        if (l->has_3d_perspective || !matrix_is_pure_affine(&l->transform)) {
            if (out_reason) *out_reason = GM_PM4_FB_WS2D_3D_PERSPECTIVE;
            return GM_PM4_FALLBACK_RADV;
        }
        if (l->op != GM_PM4_WS2D_OP_SOLID_FILL &&
            l->op != GM_PM4_WS2D_OP_LAYER_BLIT &&
            l->op != GM_PM4_WS2D_OP_ROUNDED_RECT) {
            if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
            return GM_PM4_FALLBACK_RADV;
        }
        if (l->blend != GM_PM4_WS2D_BLEND_OPAQUE &&
            l->blend != GM_PM4_WS2D_BLEND_PREMUL_SRC_OVER &&
            l->blend != GM_PM4_WS2D_BLEND_SRC_OVER) {
            if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_BLEND;
            return GM_PM4_FALLBACK_RADV;
        }
        if (l->op == GM_PM4_WS2D_OP_LAYER_BLIT) {
            if (!gm_pm4_ws2d_format_supported(l->src_mtl_format)) {
                if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_FORMAT;
                return GM_PM4_FALLBACK_RADV;
            }
            if (l->src_gpu_va == 0ull || (l->src_gpu_va & 255ull) != 0ull ||
                !va_is_canonical_48(l->src_gpu_va)) {
                if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
                return GM_PM4_FALLBACK_RADV;
            }
        }
        if (l->op == GM_PM4_WS2D_OP_ROUNDED_RECT) {
            if (!isfinite(l->corner_radius) || l->corner_radius < 0.0f) {
                if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
                return GM_PM4_FALLBACK_RADV;
            }
            if (l->src_gpu_va != 0ull && !gm_pm4_ws2d_format_supported(l->src_mtl_format)) {
                if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_FORMAT;
                return GM_PM4_FALLBACK_RADV;
            }
        }
        if (l->clip_rect.x0 >= l->clip_rect.x1 || l->clip_rect.y0 >= l->clip_rect.y1 ||
            l->clip_rect.x1 > pass->dst_width || l->clip_rect.y1 > pass->dst_height) {
            if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
            return GM_PM4_FALLBACK_RADV;
        }
    }
    return GM_PM4_OK;
}

/* ---- SDMA copy & DCN direct scanout metadata planner ---- */
gm_pm4_status_t gm_pm4_ws2d_plan_present(const gm_pm4_ws2d_pass_desc_t *pass,
                                         gm_pm4_ws2d_present_meta_t *out_meta) {
    if (!pass || !out_meta) return GM_PM4_ERR_INVALID_ARG;
    memset(out_meta, 0, sizeof(*out_meta));

    /* Check single full-frame opaque identity blit -> pure SDMA zero-shader copy opportunity. */
    if (pass->layer_count == 1u && pass->layers != NULL) {
        const gm_pm4_ws2d_layer_t *l = &pass->layers[0];
        const bool full_frame =
            (l->clip_rect.x0 == 0u && l->clip_rect.y0 == 0u &&
             l->clip_rect.x1 == pass->dst_width && l->clip_rect.y1 == pass->dst_height);
        const bool same_geom =
            (l->src_width == pass->dst_width && l->src_height == pass->dst_height &&
             l->src_mtl_format == pass->dst_mtl_format &&
             l->src_gpu_va != 0ull && l->src_gpu_va != pass->dst_gpu_va);
        if (l->op == GM_PM4_WS2D_OP_LAYER_BLIT &&
            l->blend == GM_PM4_WS2D_BLEND_OPAQUE &&
            l->filter == GM_PM4_WS2D_FILTER_NONE &&
            float_near(l->opacity, 1.0f) &&
            float_near(l->corner_radius, 0.0f) &&
            matrix_is_identity(&l->transform) &&
            full_frame && same_geom) {
            out_meta->use_sdma_direct_copy = true;
            out_meta->need_sdma_gcr_rinse = true;
            out_meta->sdma_gcr_cntl = GM_PM4_WS2D_SDMA_GCR_CNTL;
        }
    }

    /* Check DCN direct scanout eligibility (RDNA4N_SEL_SCAN_REGISTER / SCAN_PRESENT).
     * DCN ARGB2101010 uses BGRA bit order (MTLPixelFormatBGR10A2Unorm = 94), NEVER RGB10A2 (90). */
    uint32_t scan_fmt = 0u;
    if (pass->dst_mtl_format == GM_MTL_FMT_BGRA8_UNORM ||
        pass->dst_mtl_format == GM_MTL_FMT_BGRA8_SRGB) {
        scan_fmt = RDNA4N_SCAN_FMT_ARGB8888;
    } else if (pass->dst_mtl_format == GM_MTL_FMT_BGR10A2_UNORM) {
        scan_fmt = RDNA4N_SCAN_FMT_ARGB2101010;
    }

    if (scan_fmt != 0u &&
        pass->dst_bo_handle != 0u &&
        pass->dst_swizzle_mode == 0u &&
        pass->dst_pitch_bytes >= pass->dst_width * 4u &&
        (pass->dst_pitch_bytes & 255u) == 0u &&
        (pass->dst_bo_offset & 255ull) == 0ull) {
        out_meta->scanout_eligible = true;
        out_meta->scan_reg.handle      = pass->dst_bo_handle;
        out_meta->scan_reg.reserved0   = 0u;
        out_meta->scan_reg.offset      = pass->dst_bo_offset;
        out_meta->scan_reg.pitch_bytes = pass->dst_pitch_bytes;
        out_meta->scan_reg.height      = pass->dst_height;
        out_meta->scan_reg.width       = pass->dst_width;
        out_meta->scan_reg.format      = scan_fmt;
    }
    return GM_PM4_OK;
}

/* ---- Lightweight GFX12 KGQ 2D composite builder ---- */
typedef struct {
    uint32_t *buf;
    uint32_t  len;
    uint32_t  cap;
    bool      overflow;
} ws2d_ib_t;

static bool ws2d_reserve(ws2d_ib_t *ib, uint32_t need) {
    if (ib->overflow || need > ib->cap || ib->len > ib->cap - need) {
        ib->overflow = true;
        return false;
    }
    return true;
}

static void ws2d_emit_ctx_seq(ws2d_ib_t *ib, uint32_t byte_reg, const uint32_t *vals, uint32_t n) {
    if (!ws2d_reserve(ib, 2u + n)) return;
    ib->buf[ib->len++] = gm_pm4_pkt3(GM_PM4_OP_SET_CONTEXT_REG, n);
    ib->buf[ib->len++] = gm_gfx12_ctx_reg_off(byte_reg);
    for (uint32_t i = 0u; i < n; ++i) ib->buf[ib->len++] = vals[i];
}

static void ws2d_emit_sh_gfx_seq(ws2d_ib_t *ib, uint32_t byte_reg, const uint32_t *vals, uint32_t n) {
    if (!ws2d_reserve(ib, 2u + n)) return;
    ib->buf[ib->len++] = gm_pm4_pkt3(GM_PM4_OP_SET_SH_REG, n);
    ib->buf[ib->len++] = gm_gfx12_sh_reg_off(byte_reg);
    for (uint32_t i = 0u; i < n; ++i) ib->buf[ib->len++] = vals[i];
}

static void ws2d_emit_ucfg_seq(ws2d_ib_t *ib, uint32_t byte_reg, const uint32_t *vals, uint32_t n) {
    if (!ws2d_reserve(ib, 2u + n)) return;
    ib->buf[ib->len++] = gm_pm4_pkt3(GM_PM4_OP_SET_UCONFIG_REG, n);
    ib->buf[ib->len++] = gm_gfx12_ucfg_reg_off(byte_reg);
    for (uint32_t i = 0u; i < n; ++i) ib->buf[ib->len++] = vals[i];
}

static gm_pm4_status_t build_gfx_kgq_pass(const gm_pm4_ws2d_pass_desc_t *pass,
                                          uint32_t *out_ib,
                                          uint32_t cap_dw,
                                          bool emit_fence,
                                          uint64_t fence_gpu_va,
                                          uint64_t timeline_value,
                                          bool fence_interrupt,
                                          gm_pm4_ws2d_build_result_t *res) {
    uint32_t cb_info = 0u;
    if (!gm_pm4_ws2d_encode_cb_info(pass->dst_mtl_format, pass->dst_swizzle_mode == 0u, &cb_info)) {
        return GM_PM4_ERR_INVALID_ARG;
    }

    ws2d_ib_t ib = { out_ib, 0u, cap_dw, false };

    /* 1. CONTEXT_CONTROL (load_enable=1, shadow_enable=0) + prologue CLEAR_STATE */
    if (ws2d_reserve(&ib, 5u)) {
        ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_CONTEXT_CONTROL, 1u);
        ib.buf[ib.len++] = 0x80000000u;
        ib.buf[ib.len++] = 0u;
        ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_CLEAR_STATE, 0u);
        ib.buf[ib.len++] = 0u;
    }

    /* 2. Disable DB (depth/stencil unused in 2D composite) + DB_SHADER_CONTROL */
    uint32_t db_render = 0u;
    uint32_t db_shader_depth[2] = {
        GM_DB_Z_ORDER_EARLY_Z_THEN_LATE_Z | GM_DB_ALPHA_TO_MASK_DISABLE,
        0u /* DB_DEPTH_CONTROL: Z/stencil disabled */
    };
    ws2d_emit_ctx_seq(&ib, GM_R_028000_DB_RENDER_CONTROL, &db_render, 1u);
    ws2d_emit_ctx_seq(&ib, GM_R_02806C_DB_SHADER_CONTROL, db_shader_depth, 2u);

    /* 3. Screen scissor, window scissor, and cliprect 0 covering full render target */
    uint32_t tl_full = 0u;
    uint32_t br_full = (pass->dst_width & 0x7FFFu) | ((pass->dst_height & 0x7FFFu) << 16);
    uint32_t scr_sc[2] = { tl_full, br_full };
    ws2d_emit_ctx_seq(&ib, GM_R_028180_PA_SC_SCREEN_SCISSOR_TL, scr_sc, 2u);
    uint32_t win_clip[5] = { tl_full, br_full, 0xFFFFu, tl_full, br_full };
    ws2d_emit_ctx_seq(&ib, GM_R_028204_PA_SC_WINDOW_SCISSOR_TL, win_clip, 5u);

    /* 4. SPI PS export/interpolation state (0x28650..0x28660 contiguous) */
    uint32_t col_export = (pass->dst_mtl_format == GM_MTL_FMT_RGBA16_FLOAT)
                              ? GM_SPI_SHADER_FP16_ABGR
                              : GM_SPI_SHADER_32_ABGR;
    uint32_t ps_in = GM_SPI_PS_INPUT_LINEAR_CENTER_ENA |
                     GM_SPI_PS_INPUT_POS_X_FLOAT_ENA |
                     GM_SPI_PS_INPUT_POS_Y_FLOAT_ENA;
    uint32_t spi_ps_cfg[5] = {
        GM_SPI_SHADER_ZERO, /* SPI_SHADER_Z_FORMAT (0x28650) */
        col_export,         /* SPI_SHADER_COL_FORMAT (0x28654) */
        0u,                 /* SPI_BARYC_CNTL (0x28658) */
        ps_in,              /* SPI_PS_INPUT_ENA (0x2865C) */
        ps_in               /* SPI_PS_INPUT_ADDR (0x28660) */
    };
    ws2d_emit_ctx_seq(&ib, GM_R_028650_SPI_SHADER_Z_FORMAT, spi_ps_cfg, 5u);

    /* 5. PA_CL_VTE_CNTL + CB target/shader masks/color control + PA_SC_MODE_CNTL_0/1 + VGT_SHADER_STAGES_EN */
    uint32_t pa_vte = GM_PA_CL_VTE_VPORT_XY_W0;
    ws2d_emit_ctx_seq(&ib, GM_R_028814_PA_CL_VTE_CNTL, &pa_vte, 1u);

    uint32_t cb_masks_ctrl[3] = { 0xFu, 0xFu, GM_CB_COLOR_CONTROL_NORMAL_COPY };
    ws2d_emit_ctx_seq(&ib, GM_R_028850_CB_TARGET_MASK, cb_masks_ctrl, 3u);

    uint32_t pa_sc_mode[2] = { GM_PA_SC_MODE0_VPORT_SCISSOR_EN, GM_PA_SC_MODE1_WALK_DEFAULTS };
    ws2d_emit_ctx_seq(&ib, GM_R_028A48_PA_SC_MODE_CNTL_0, pa_sc_mode, 2u);

    uint32_t vgt_stages = GM_VGT_STAGES_GS_EN |
                          GM_VGT_STAGES_PRIMGEN_PASSTHRU_NO_MSG |
                          (pass->vs_shader->meta.wave32 ? GM_VGT_STAGES_GS_W32_EN : 0u);
    ws2d_emit_ctx_seq(&ib, GM_R_028A98_VGT_SHADER_STAGES_EN, &vgt_stages, 1u);

    /* 6. CB_COLOR0 surface descriptors (0x28C60..0x28C70 contiguous + ATTRIB2/3 + BASE_EXT + INFO) */
    uint32_t cb_core[5] = {
        (uint32_t)(pass->dst_gpu_va >> 8), /* CB_COLOR0_BASE (0x28C60) */
        0u,                                /* CB_COLOR0_VIEW (0x28C64) */
        0u,                                /* CB_COLOR0_VIEW2 (0x28C68: MIP_LEVEL=0) */
        0u,                                /* CB_COLOR0_ATTRIB (0x28C6C: 1x MSAA) */
        GM_CB_FDCC_FRAGMENT_COMPRESS_DISABLE /* CB_COLOR0_FDCC_CONTROL (0x28C70) */
    };
    ws2d_emit_ctx_seq(&ib, GM_R_028C60_CB_COLOR0_BASE, cb_core, 5u);

    uint32_t cb_attrib23[2] = {
        ((pass->dst_height - 1u) & 0xFFFFu) | (((pass->dst_width - 1u) & 0xFFFFu) << 16),
        ((pass->dst_swizzle_mode & 0x7u) << 15) | (1u << 24) /* RESOURCE_TYPE=2D */
    };
    ws2d_emit_ctx_seq(&ib, GM_R_028C78_CB_COLOR0_ATTRIB2, cb_attrib23, 2u);

    uint32_t cb_base_ext = (uint32_t)(pass->dst_gpu_va >> 40);
    ws2d_emit_ctx_seq(&ib, GM_R_028E40_CB_COLOR0_BASE_EXT, &cb_base_ext, 1u);
    ws2d_emit_ctx_seq(&ib, GM_R_028EC0_CB_COLOR0_INFO, &cb_info, 1u);

    /* 7. UCONFIG: VGT_PRIMITIVE_TYPE (TRISTRIP) + GE_CNTL (GFX12 NGG subgroup geometry) */
    uint32_t prim_type = GM_VGT_PT_TRISTRIP;
    ws2d_emit_ucfg_seq(&ib, GM_R_030908_VGT_PRIMITIVE_TYPE, &prim_type, 1u);
    uint32_t ge_cntl = (128u & 0x1FFu) | ((128u & 0x1FFu) << 9) | ((127u & 0x1FFu) << 21);
    ws2d_emit_ucfg_seq(&ib, GM_R_03096C_GE_CNTL, &ge_cntl, 1u);

    /* 8. Bind cached ACO NGG-VS/GS (LO/HI @ 0xB210, RSRC1/2 @ 0xB228) + PS (@ 0xB020..0xB02C) */
    uint32_t gs_pgm[2] = {
        (uint32_t)(pass->vs_shader->entry_gpu_va >> 8),
        (uint32_t)(pass->vs_shader->entry_gpu_va >> 40)
    };
    ws2d_emit_sh_gfx_seq(&ib, GM_R_00B210_SPI_SHADER_PGM_LO_GS, gs_pgm, 2u);

    uint32_t gs_rsrc[2] = {
        pass->vs_shader->meta.rsrc1,
        pass->vs_shader->meta.rsrc2
    };
    ws2d_emit_sh_gfx_seq(&ib, GM_R_00B228_SPI_SHADER_PGM_RSRC1_GS, gs_rsrc, 2u);

    uint32_t ps_regs[4] = {
        (uint32_t)(pass->ps_shader->entry_gpu_va >> 8),
        (uint32_t)(pass->ps_shader->entry_gpu_va >> 40),
        pass->ps_shader->meta.rsrc1,
        pass->ps_shader->meta.rsrc2
    };
    ws2d_emit_sh_gfx_seq(&ib, GM_R_00B020_SPI_SHADER_PGM_LO_PS, ps_regs, 4u);

    /* 8. Per-layer draw emission with dirty blend & scissor elision */
    bool have_blend = false;
    uint32_t last_blend_word = 0u;
    bool have_scissor = false;
    uint32_t last_sc_tl = 0u;
    uint32_t last_sc_br = 0u;

    for (uint32_t i = 0u; i < pass->layer_count; ++i) {
        const gm_pm4_ws2d_layer_t *l = &pass->layers[i];
        uint32_t sc_tl = (l->clip_rect.x0 & 0x7FFFu) | ((l->clip_rect.y0 & 0x7FFFu) << 16);
        uint32_t sc_br = (l->clip_rect.x1 & 0x7FFFu) | ((l->clip_rect.y1 & 0x7FFFu) << 16);
        if (!have_scissor || sc_tl != last_sc_tl || sc_br != last_sc_br) {
            uint32_t sc[2] = { sc_tl, sc_br };
            ws2d_emit_ctx_seq(&ib, GM_R_028240_PA_SC_GENERIC_SCISSOR_TL, sc, 2u);
            last_sc_tl = sc_tl;
            last_sc_br = sc_br;
            have_scissor = true;
        } else {
            ++res->scissor_elisions;
        }

        uint32_t blend_word = encode_ws2d_blend(l->blend);
        if (!have_blend || blend_word != last_blend_word) {
            ws2d_emit_ctx_seq(&ib, GM_R_028780_CB_BLEND0_CONTROL, &blend_word, 1u);
            last_blend_word = blend_word;
            have_blend = true;
        } else {
            ++res->blend_elisions;
        }

        /* Pass layer descriptor BDA pointer & op/index in SPI_SHADER_USER_DATA_PS_0..3 */
        uint32_t ud[4] = {
            (uint32_t)(l->layer_desc_va & 0xFFFFFFFFull),
            (uint32_t)(l->layer_desc_va >> 32),
            (uint32_t)l->op,
            i
        };
        ws2d_emit_sh_gfx_seq(&ib, GM_R_00B030_SPI_SHADER_USER_DATA_PS_0, ud, 4u);

        /* DRAW_INDEX_AUTO (4 vertices, TRISTRIP quad, DI_SRC_SEL_AUTO_INDEX=2) */
        if (ws2d_reserve(&ib, 3u)) {
            ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_DRAW_INDEX_AUTO, 1u);
            ib.buf[ib.len++] = 4u;
            ib.buf[ib.len++] = 2u;
        }
        ++res->draws_emitted;
    }

    /*
     * 9. Context Desync Guard epilogue:
     *    PS_PARTIAL_FLUSH + DB_CACHE_FLUSH_AND_INV (HiZ/DB) +
     *    CACHE_FLUSH_AND_INV_EVENT (CB/DB) + ACQUIRE_MEM (full L2/GL2/GL1/GL0 rinse) +
     *    PFP_SYNC_ME + trailing CLEAR_STATE so shared KGQ never leaks dirty state to RADV.
     */
    if (ws2d_reserve(&ib, 18u)) {
        ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u);
        ib.buf[ib.len++] = GM_GFX12_EVENT_WORD_PS_PARTIAL_FLUSH;
        ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u);
        ib.buf[ib.len++] = GM_GFX12_EVENT_WORD_DB_CACHE_FLUSH_AND_INV;
        ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u);
        ib.buf[ib.len++] = GM_GFX12_EVENT_WORD_CACHE_FLUSH_AND_INV;
        ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_ACQUIRE_MEM, 6u);
        ib.buf[ib.len++] = 0u;
        ib.buf[ib.len++] = 0xFFFFFFFFu;
        ib.buf[ib.len++] = 0x00FFFFFFu;
        ib.buf[ib.len++] = 0u;
        ib.buf[ib.len++] = 0u;
        ib.buf[ib.len++] = 10u;
        ib.buf[ib.len++] = GM_GCR_CNTL_DEVICE_FULL;
        ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_PFP_SYNC_ME, 0u);
        ib.buf[ib.len++] = 0u;
        ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_CLEAR_STATE, 0u);
        ib.buf[ib.len++] = 0u;
    }

    /* 10. Optional 64-bit timeline RELEASE_MEM */
    if (emit_fence) {
        if (fence_gpu_va == 0ull || (fence_gpu_va & 7ull) != 0ull || !va_is_canonical_48(fence_gpu_va)) {
            return GM_PM4_ERR_INVALID_ARG;
        }
        if (ws2d_reserve(&ib, 8u)) {
            ib.buf[ib.len++] = gm_pm4_pkt3(GM_PM4_OP_RELEASE_MEM, 6u);
            ib.buf[ib.len++] = gm_pm4_release_mem_dw1(GM_GFX12_EVENT_CACHE_FLUSH_AND_INV_TS, true);
            ib.buf[ib.len++] = gm_pm4_release_mem_dw2(
                GM_RM_DATA_SEL_64BIT,
                fence_interrupt ? GM_RM_INT_SEL_SEND_INT : GM_RM_INT_SEL_NONE);
            ib.buf[ib.len++] = (uint32_t)(fence_gpu_va & 0xFFFFFFF8ull);
            ib.buf[ib.len++] = (uint32_t)(fence_gpu_va >> 32);
            ib.buf[ib.len++] = (uint32_t)(timeline_value & 0xFFFFFFFFull);
            ib.buf[ib.len++] = (uint32_t)(timeline_value >> 32);
            ib.buf[ib.len++] = 0u;
        }
    }

    /* 11. Pad to 8-dword boundary */
    uint32_t pad = (8u - (ib.len & 7u)) & 7u;
    if (pad > 0u && ws2d_reserve(&ib, pad)) {
        for (uint32_t i = 0u; i < pad; ++i) ib.buf[ib.len++] = GM_PM4_PKT3_NOP1;
    }

    if (ib.overflow) return GM_PM4_ERR_IB_OVERFLOW;
    res->len_dw = ib.len;
    res->hw_ip_type = RDNA4N_HW_IP_GFX;
    res->emitted_clear_state = true;
    res->emitted_hiz_l2_tlb_flush = true;
    res->needs_radv_full_state_reemit = true;
    return GM_PM4_OK;
}

static gm_pm4_status_t build_compute_2d_pass(const gm_pm4_ws2d_pass_desc_t *pass,
                                             uint32_t *out_ib,
                                             uint32_t cap_dw,
                                             bool emit_fence,
                                             uint64_t fence_gpu_va,
                                             uint64_t timeline_value,
                                             bool fence_interrupt,
                                             gm_pm4_ws2d_build_result_t *res) {
    gm_pm4_compute_encoder_t enc;
    gm_pm4_status_t st = gm_pm4_compute_encoder_init_fixed(&enc, pass->gc_version, out_ib, cap_dw);
    if (st != GM_PM4_OK) return st;

    st = gm_pm4_compute_set_shader(&enc, pass->compute_shader);
    if (st != GM_PM4_OK) return st;
    st = gm_pm4_compute_set_threads(&enc, 8u, 8u, 1u);
    if (st != GM_PM4_OK) return st;

    for (uint32_t i = 0u; i < pass->layer_count; ++i) {
        const gm_pm4_ws2d_layer_t *l = &pass->layers[i];
        uint32_t clip_w = l->clip_rect.x1 - l->clip_rect.x0;
        uint32_t clip_h = l->clip_rect.y1 - l->clip_rect.y0;
        uint32_t gx = (clip_w + 7u) / 8u;
        uint32_t gy = (clip_h + 7u) / 8u;

        uint32_t ud[6] = {
            (uint32_t)(pass->dst_gpu_va & 0xFFFFFFFFull),
            (uint32_t)(pass->dst_gpu_va >> 32),
            (uint32_t)(l->layer_desc_va & 0xFFFFFFFFull),
            (uint32_t)(l->layer_desc_va >> 32),
            (l->clip_rect.x0 & 0xFFFFu) | ((l->clip_rect.y0 & 0xFFFFu) << 16),
            (clip_w & 0xFFFFu) | ((clip_h & 0xFFFFu) << 16)
        };
        st = gm_pm4_compute_set_user_data(&enc, 0u, ud, 6u);
        if (st != GM_PM4_OK) return st;

        st = gm_pm4_compute_dispatch_direct(&enc, gx, gy, 1u, false);
        if (st != GM_PM4_OK) return st;

        if (i + 1u < pass->layer_count) {
            st = gm_pm4_compute_emit_barrier(&enc, GM_PM4_BARRIER_TEXTURE);
            if (st != GM_PM4_OK) return st;
        }
    }

    st = gm_pm4_compute_emit_state_reset(&enc);
    if (st != GM_PM4_OK) return st;

    if (emit_fence) {
        st = gm_pm4_compute_emit_release_mem(&enc, fence_gpu_va, timeline_value, fence_interrupt, true);
        if (st != GM_PM4_OK) return st;
    }

    st = gm_pm4_compute_encoder_finalize(&enc);
    if (st != GM_PM4_OK) return st;

    res->len_dw = enc.len_dw;
    res->draws_emitted = enc.dispatches_emitted;
    res->hw_ip_type = RDNA4N_HW_IP_COMPUTE;
    res->emitted_clear_state = false;
    res->emitted_hiz_l2_tlb_flush = true;
    res->needs_radv_full_state_reemit = false; /* Dedicated compute queue does not dirty KGQ */
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_ws2d_build_pass(const gm_pm4_ws2d_pass_desc_t *pass,
                                       uint32_t *out_ib,
                                       uint32_t cap_dw,
                                       bool emit_fence,
                                       uint64_t fence_gpu_va,
                                       uint64_t timeline_value,
                                       bool fence_interrupt,
                                       gm_pm4_fallback_reason_t *out_reason,
                                       gm_pm4_ws2d_build_result_t *out_result) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (out_result) memset(out_result, 0, sizeof(*out_result));
    if (!pass || !out_ib || cap_dw == 0u || !out_result) {
        return GM_PM4_ERR_INVALID_ARG;
    }

    gm_pm4_status_t elig = gm_pm4_ws2d_can_handle(pass, out_reason);
    if (elig != GM_PM4_OK) {
        return elig;
    }

    gm_pm4_status_t pst = gm_pm4_ws2d_plan_present(pass, &out_result->present);
    if (pst != GM_PM4_OK) return pst;

    if (pass->mode == GM_PM4_WS2D_MODE_GFX_KGQ) {
        return build_gfx_kgq_pass(pass, out_ib, cap_dw,
                                  emit_fence, fence_gpu_va, timeline_value, fence_interrupt,
                                  out_result);
    }
    return build_compute_2d_pass(pass, out_ib, cap_dw,
                                 emit_fence, fence_gpu_va, timeline_value, fence_interrupt,
                                 out_result);
}

gm_pm4_status_t gm_pm4_ws2d_frame_submit(const gm_pm4_ws2d_build_result_t *built,
                                         uint32_t ctx_id,
                                         uint64_t ib_gpu_va,
                                         bool has_fence,
                                         uint32_t fence_handle,
                                         uint32_t fence_offset,
                                         gm_pm4_ws2d_submit_frame_t *out_frame) {
    if (!built || !out_frame || built->len_dw == 0u ||
        built->len_dw > GM_GFX12_MAX_IB_DWORDS) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (built->hw_ip_type != RDNA4N_HW_IP_GFX && built->hw_ip_type != RDNA4N_HW_IP_COMPUTE) {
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
    out_frame->ib.ip_type     = built->hw_ip_type;
    out_frame->ib.ip_instance = 0u;
    out_frame->ib.ring        = 0u;
    return GM_PM4_OK;
}
