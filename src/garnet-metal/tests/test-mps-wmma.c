/*
 * test-mps-wmma.c - Host tests for RDNA 4 GFX12 WMMA
 * implicit-GEMM Conv2D fast path (`garnet_mps_wmma.h` + `garnet_mps_wmma_spv.h`).
 *
 * Covers:
 *  1. `GARNET_MPS_WMMA` kill-switch / mode parsing and GFX12 BF16 WMMA cap gating.
 *  2. Structural SPIR-V recognizer across all 7 epilogue modes & 3 conv kinds +
 *     fail-closed rejection of FP16, unknown buf26/buf23 offsets, unknown activations,
 *     atomics, calls, bindless, and non-wave32 shaders.
 *  3. Dispatch-time parameter validation (stride, pad, kernel size, N==1, OC vs gridY,
 *     buffer bounds, SSBO alignment, aliasing) + fail-closed rejections.
 *  4. FP32 numerical accuracy verification (`max_abs < 1e-4`) of 3-term BF16-split
 *     WMMA vs IEEE FP32 NHWC Conv2D across SR/FT/BB layer shapes & all epilogues.
 *  5. Embedded GFX12 cooperative-matrix SPIR-V binary integrity check.
 */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_mps_wmma.h"
#include "garnet_mps_wmma_spv.h"

static void put_u32_le(uint8_t *p, size_t off, uint32_t v) {
    memcpy(p + off, &v, sizeof(v));
}

static void put_i32_le(uint8_t *p, size_t off, int32_t v) {
    memcpy(p + off, &v, sizeof(v));
}

/* Minimal SPIR-V builder for testing garnet_mps_wmma_match_spv without external files. */
typedef struct {
    uint32_t w[2048];
    size_t   n;
} spv_buf_t;

static void spv_emit(spv_buf_t *b, uint16_t op, const uint32_t *args, size_t nargs) {
    assert(b->n + 1u + nargs < sizeof(b->w) / sizeof(b->w[0]));
    b->w[b->n++] = ((uint32_t)(1u + nargs) << 16u) | (uint32_t)op;
    for (size_t i = 0u; i < nargs; ++i) b->w[b->n++] = args[i];
}

static void build_test_plan(rdna4x_v4_bind_plan_t *plan, const uint32_t *slots, uint32_t nslots) {
    memset(plan, 0, sizeof(*plan));
    plan->push_window = 256u;
    plan->push_range_offset = 0u;
    plan->push_range_size = 84u;
    plan->push_stage_mask = 32u;
    plan->nset0 = nslots;
    for (uint32_t i = 0u; i < nslots; ++i) {
        plan->set0[i] = (rdna4x_v4_set0_binding_t){
            .binding = i,
            .vk_type = 7u, /* VK_DESCRIPTOR_TYPE_STORAGE_BUFFER */
            .count = 1u,
            .stage_mask = 32u,
            .source_kind = RDNA4X_V4_SET0_SRC_BUFFER,
            .slot_stage = RDNA4X_V4_STAGE_KERNEL,
            .slot_index = slots[i],
        };
    }
    plan->nstages = 1u;
    rdna4x_v4_stage_plan_t *sp = &plan->stages[0];
    sp->stage = RDNA4X_V4_STAGE_KERNEL;
    sp->vk_stage = 32u;
    strcpy(sp->entry, "main");
    sp->required_subgroup_size = 32u;
    sp->require_full_subgroups = 1u;
    sp->npush = nslots + 1u;
    sp->push[0] = (rdna4x_v4_push_entry_t){
        .kind = RDNA4X_V4_PF_DISPATCH_REGION, .offset = 0u, .size = 32u,
    };
    for (uint32_t i = 0u; i < nslots; ++i) {
        sp->push[i + 1u] = (rdna4x_v4_push_entry_t){
            .kind = RDNA4X_V4_PF_SLOT_BIND_OFFSET,
            .slot_stage = RDNA4X_V4_STAGE_KERNEL,
            .slot_index = slots[i],
            .offset = 32u + i * 4u,
            .size = 4u,
        };
    }
}

typedef struct {
    const uint32_t *b26_offs;
    size_t          nb26;
    const uint32_t *b23_offs;
    size_t          nb23;
    uint32_t        mem_b26;
    uint32_t        mem_b23;
    uint32_t        tile_n_shift;
    uint32_t        float_width;
    const float    *fconsts;
    size_t          nfconsts;
    const uint32_t *float_ext_ops;
    size_t          nfloat_ext;
    int             emit_int_smin_smax;
    uint16_t        extra_bad_op;
} synth_spv_cfg_t;

static void build_synth_conv_spv(spv_buf_t *b, const synth_spv_cfg_t *cfg) {
    memset(b, 0, sizeof(*b));
    /* Header: magic, version 1.5, generator, bound (patched at end), schema */
    b->w[0] = GMPS_SPV_MAGIC;
    b->w[1] = 0x00010500u;
    b->w[2] = 0u;
    b->w[3] = 256u;
    b->w[4] = 0u;
    b->n = 5u;

    /* IDs:
     *  1 = GLSL.std.450
     *  2 = %void, 3 = %fn_ty, 4 = %uint, 5 = %float, 6 = %v3uint
     *  7 = %ptr_push, 8 = %push_var, 9 = %wgid_var
     *  10 = %const_mem_b26, 11 = %const_mem_b23, 12 = %const_tile_shift
     *  20 = %ac_b26, 21 = %ld_b26, 22 = %off_b26
     *  23 = %ac_b23, 24 = %ld_b23, 25 = %off_b23
     *  26 = %wgid_ld, 27 = %wg_y, 28 = %wg_y_shl
     *  30 = %main_fn, 31 = %cond, 32 = %zero_u, 33 = %dummy_f
     *  40+ = dynamic constants & ops
     */
    uint32_t ext_args[5] = { 1u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0u }; /* "GLSL.std.450\0" */
    spv_emit(b, GMPS_SPV_OP_EXT_INST_IMP, ext_args, 5u);

    uint32_t dec_wg[3] = { 9u, GMPS_SPV_DEC_BUILTIN, GMPS_SPV_BI_WORKGROUP_ID };
    spv_emit(b, GMPS_SPV_OP_DECORATE, dec_wg, 3u);

    uint32_t t_uint[3] = { 4u, 32u, 0u };
    spv_emit(b, GMPS_SPV_OP_TYPE_INT, t_uint, 3u);
    uint32_t t_flt[2] = { 5u, cfg->float_width ? cfg->float_width : 32u };
    spv_emit(b, GMPS_SPV_OP_TYPE_FLOAT, t_flt, 2u);
    uint32_t v_push[3] = { 7u, 8u, GMPS_SPV_SC_PUSH_CONST };
    spv_emit(b, GMPS_SPV_OP_VARIABLE, v_push, 3u);

    uint32_t c_m26[3] = { 4u, 10u, cfg->mem_b26 };
    spv_emit(b, GMPS_SPV_OP_CONSTANT, c_m26, 3u);
    if (cfg->mem_b23) {
        uint32_t c_m23[3] = { 4u, 11u, cfg->mem_b23 };
        spv_emit(b, GMPS_SPV_OP_CONSTANT, c_m23, 3u);
    }
    uint32_t c_sh[3] = { 4u, 12u, cfg->tile_n_shift };
    spv_emit(b, GMPS_SPV_OP_CONSTANT, c_sh, 3u);
    uint32_t c_z[3] = { 4u, 32u, 0u };
    spv_emit(b, GMPS_SPV_OP_CONSTANT, c_z, 3u);

    uint32_t next_id = 40u;
    for (size_t i = 0u; i < cfg->nfconsts; ++i) {
        uint32_t bits = 0u;
        memcpy(&bits, &cfg->fconsts[i], sizeof(bits));
        uint32_t cf[3] = { 5u, next_id++, bits };
        spv_emit(b, GMPS_SPV_OP_CONSTANT, cf, 3u);
    }

    uint32_t b26_cids[32];
    for (size_t i = 0u; i < cfg->nb26; ++i) {
        b26_cids[i] = next_id++;
        uint32_t cu[3] = { 4u, b26_cids[i], cfg->b26_offs[i] };
        spv_emit(b, GMPS_SPV_OP_CONSTANT, cu, 3u);
    }
    uint32_t b23_cids[16];
    for (size_t i = 0u; i < cfg->nb23; ++i) {
        b23_cids[i] = next_id++;
        uint32_t cu[3] = { 4u, b23_cids[i], cfg->b23_offs[i] };
        spv_emit(b, GMPS_SPV_OP_CONSTANT, cu, 3u);
    }

    uint32_t fn_args[4] = { 2u, 30u, 0u, 3u };
    spv_emit(b, GMPS_SPV_OP_FUNCTION, fn_args, 4u);

    /* Push offset chains for buf26 & buf23 */
    uint32_t ac26[4] = { 7u, 20u, 8u, 10u };
    spv_emit(b, GMPS_SPV_OP_ACCESS_CHAIN, ac26, 4u);
    uint32_t ld26[3] = { 4u, 21u, 20u };
    spv_emit(b, GMPS_SPV_OP_LOAD, ld26, 3u);
    uint32_t sel26[5] = { 4u, 22u, 31u, 32u, 21u };
    spv_emit(b, GMPS_SPV_OP_SELECT, sel26, 5u);

    if (cfg->mem_b23) {
        uint32_t ac23[4] = { 7u, 23u, 8u, 11u };
        spv_emit(b, GMPS_SPV_OP_ACCESS_CHAIN, ac23, 4u);
        uint32_t ld23[3] = { 4u, 24u, 23u };
        spv_emit(b, GMPS_SPV_OP_LOAD, ld23, 3u);
        uint32_t sel23[5] = { 4u, 25u, 31u, 32u, 24u };
        spv_emit(b, GMPS_SPV_OP_SELECT, sel23, 5u);
    }

    /* WorkGroupID.y << tile_n_shift */
    uint32_t ldwg[3] = { 6u, 26u, 9u };
    spv_emit(b, GMPS_SPV_OP_LOAD, ldwg, 3u);
    uint32_t exy[4] = { 4u, 27u, 26u, 1u };
    spv_emit(b, GMPS_SPV_OP_COMP_EXTRACT, exy, 4u);
    uint32_t shly[4] = { 4u, 28u, 27u, 12u };
    spv_emit(b, GMPS_SPV_OP_SHL, shly, 4u);

    /* buf26 offset accesses */
    for (size_t i = 0u; i < cfg->nb26; ++i) {
        if (cfg->b26_offs[i] == 0u) {
            uint32_t shr[4] = { 4u, next_id++, 22u, 32u };
            spv_emit(b, GMPS_SPV_OP_SHR_LOGICAL, shr, 4u);
        } else {
            uint32_t add[4] = { 4u, next_id++, 22u, b26_cids[i] };
            spv_emit(b, GMPS_SPV_OP_IADD, add, 4u);
        }
    }
    /* buf23 offset accesses */
    for (size_t i = 0u; i < cfg->nb23; ++i) {
        uint32_t add[4] = { 4u, next_id++, 25u, b23_cids[i] };
        spv_emit(b, GMPS_SPV_OP_IADD, add, 4u);
    }

    /* Inner dot-product FMul */
    uint32_t fm[4] = { 5u, next_id++, 33u, 33u };
    spv_emit(b, GMPS_SPV_OP_FMUL, fm, 4u);

    if (cfg->emit_int_smin_smax) {
        uint32_t smin[6] = { 4u, next_id++, 1u, GMPS_GLSL_SMIN, 32u, 32u };
        spv_emit(b, GMPS_SPV_OP_EXT_INST, smin, 6u);
        uint32_t smax[6] = { 4u, next_id++, 1u, GMPS_GLSL_SMAX, 32u, 32u };
        spv_emit(b, GMPS_SPV_OP_EXT_INST, smax, 6u);
    }

    for (size_t i = 0u; i < cfg->nfloat_ext; ++i) {
        uint32_t ex[6] = { 5u, next_id++, 1u, cfg->float_ext_ops[i], 33u, 33u };
        spv_emit(b, GMPS_SPV_OP_EXT_INST, ex, 6u);
    }

    if (cfg->extra_bad_op) {
        uint32_t bad[4] = { 5u, next_id++, 33u, 33u };
        spv_emit(b, cfg->extra_bad_op, bad, 4u);
    }

    b->w[3] = next_id + 1u;
}

static void test_env_mode_and_caps(void) {
    /* Opt-in and mode parsing */
    assert(garnet_mps_wmma_parse_mode(0, NULL) == GARNET_MPS_WMMA_OFF);
    assert(garnet_mps_wmma_parse_mode(0, "") == GARNET_MPS_WMMA_OFF);
    assert(garnet_mps_wmma_parse_mode(0, "0") == GARNET_MPS_WMMA_OFF);
    assert(garnet_mps_wmma_parse_mode(0, "off") == GARNET_MPS_WMMA_OFF);
    assert(garnet_mps_wmma_parse_mode(0, "false") == GARNET_MPS_WMMA_OFF);
    assert(garnet_mps_wmma_parse_mode(0, "1") == GARNET_MPS_WMMA_FP32_SPLIT);
    assert(garnet_mps_wmma_parse_mode(0, "split") == GARNET_MPS_WMMA_FP32_SPLIT);
    assert(garnet_mps_wmma_parse_mode(0, "2") == GARNET_MPS_WMMA_BF16_FAST);
    assert(garnet_mps_wmma_parse_mode(0, "fast") == GARNET_MPS_WMMA_BF16_FAST);
    assert(garnet_mps_wmma_parse_mode(0, "bogus") == GARNET_MPS_WMMA_OFF);
    /* Never enabled in WindowServer */
    assert(garnet_mps_wmma_parse_mode(1, "1") == GARNET_MPS_WMMA_OFF);
    assert(garnet_mps_wmma_parse_mode(1, "2") == GARNET_MPS_WMMA_OFF);

    /* Device capability gate */
    rdna4dc_matrix_caps mc = {0};
    mc.count = 1u;
    mc.types = RDNA4DC_MATRIX_F16 | RDNA4DC_MATRIX_BF16;
    mc.rows[0] = (rdna4dc_matrix_row){
        .m_size = 16u, .n_size = 16u, .k_size = 16u,
        .subgroup = 1,
        .a_type = RDNA4DC_MATRIX_BF16, .b_type = RDNA4DC_MATRIX_BF16,
        .c_type = RDNA4DC_MATRIX_F32,  .result_type = RDNA4DC_MATRIX_F32,
        .saturating = 0,
    };
    assert(garnet_mps_wmma_device_caps_ok(&mc, 1, 1, 32u, 64u, 1, 1024u) == 1);
    assert(garnet_mps_wmma_device_caps_ok(NULL, 1, 1, 32u, 64u, 1, 1024u) == 0);
    assert(garnet_mps_wmma_device_caps_ok(&mc, 0, 1, 32u, 64u, 1, 1024u) == 0);
    assert(garnet_mps_wmma_device_caps_ok(&mc, 1, 0, 32u, 64u, 1, 1024u) == 0);
    assert(garnet_mps_wmma_device_caps_ok(&mc, 1, 1, 64u, 64u, 1, 1024u) == 0);
    assert(garnet_mps_wmma_device_caps_ok(&mc, 1, 1, 32u, 64u, 0, 1024u) == 0);
    assert(garnet_mps_wmma_device_caps_ok(&mc, 1, 1, 32u, 64u, 1, 64u) == 0);

    rdna4dc_matrix_caps no_bf16 = mc;
    no_bf16.types = RDNA4DC_MATRIX_F16;
    assert(garnet_mps_wmma_device_caps_ok(&no_bf16, 1, 1, 32u, 64u, 1, 1024u) == 0);
}

static void test_spv_recognizer_and_fail_closed(void) {
    static const uint32_t slots_a[] = { 26u, 27u, 28u, 29u };
    static const uint32_t slots_b[] = { 2u, 3u, 23u, 26u, 28u, 29u };
    static const uint32_t slots_c[] = { 2u, 3u, 4u, 23u, 26u, 28u, 29u };
    static const uint32_t slots_d[] = { 0u, 2u, 3u, 23u, 26u, 28u, 29u };

    static const uint32_t b26_1x1_unstitched[] = { 0u, 8u, 12u, 16u, 32u, 96u, 112u, 144u, 176u };
    static const uint32_t b26_1x1[]            = { 0u, 8u, 16u, 32u, 96u, 112u, 144u, 176u };
    static const uint32_t b26_kxk_s1[]         = { 0u, 8u, 16u, 24u, 32u, 40u, 44u, 48u, 64u, 112u, 144u, 176u };
    static const uint32_t b26_kxk_strided[]    = { 0u, 8u, 16u, 24u, 32u, 40u, 44u, 48u, 52u, 64u, 144u, 160u };
    static const uint32_t b26_unknown_off[]    = { 0u, 8u, 16u, 24u, 32u, 40u, 44u, 48u, 56u /* dilation */, 64u, 144u };

    static const uint32_t b23_b[]     = { 192u, 272u, 276u, 280u };
    static const uint32_t b23_c[]     = { 192u, 272u, 276u, 280u, 352u, 356u, 360u };
    static const uint32_t b23_d[]     = { 32u, 36u, 40u, 192u, 272u, 276u, 280u };
    static const uint32_t b23_pixsh[] = { 192u, 272u, 276u, 280u, 416u, 420u, 424u, 428u };
    static const uint32_t b23_short[] = { 192u, 272u };

    static const float fc_zero[] = { 0.0f };
    static const float fc_relu6[] = { 0.0f, 6.0f };
    static const float fc_tanh[] = { 0.0f, 0.5f, 10.0f };
    static const float fc_lrelu[] = { 0.0f, 0.2f };

    static const uint32_t ext_relu[] = { GMPS_GLSL_NMAX };
    static const uint32_t ext_relu6[] = { GMPS_GLSL_NCLAMP };
    static const uint32_t ext_tanh[] = { GMPS_GLSL_NMIN, GMPS_GLSL_TANH };
    static const uint32_t ext_exp[] = { 27u /* GLSL Exp */ };

    rdna4x_v4_bind_plan_t plan;
    spv_buf_t spv;
    garnet_mps_wmma_kernel_info_t info;

    /* 1. Unstitched 1x1 */
    build_test_plan(&plan, slots_a, 4u);
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_1x1_unstitched, .nb26 = 9u, .mem_b26 = 1u, .tile_n_shift = 6u,
        .fconsts = fc_zero, .nfconsts = 1u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 1);
    assert(info.conv_kind == GARNET_MPS_CONV_1X1 && info.epilogue == GARNET_MPS_EPI_NONE);
    assert(info.out_slot == 27 && info.bias_slot == -1 && info.res_slot == -1 && info.tile_n_shift == 6u);

    /* Wrong kernel name -> fail closed */
    assert(garnet_mps_wmma_match_spv("depthwiseConv_3x3", &plan, spv.w, spv.n, &info) == 0);

    /* 2. Stitched 3x3 stride=1 BIAS (with integer SMin/SMax K-tail) */
    build_test_plan(&plan, slots_b, 6u);
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_kxk_s1, .nb26 = 12u, .b23_offs = b23_b, .nb23 = 4u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u,
        .fconsts = fc_zero, .nfconsts = 1u, .emit_int_smin_smax = 1,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 1);
    assert(info.conv_kind == GARNET_MPS_CONV_KXK_STRIDE1 && info.epilogue == GARNET_MPS_EPI_BIAS);

    /* 3. Strided KxK + ReLU6 */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_kxk_strided, .nb26 = 12u, .b23_offs = b23_b, .nb23 = 4u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 5u,
        .fconsts = fc_relu6, .nfconsts = 2u, .float_ext_ops = ext_relu6, .nfloat_ext = 1u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 1);
    assert(info.conv_kind == GARNET_MPS_CONV_KXK_STRIDED && info.epilogue == GARNET_MPS_EPI_BIAS_RELU6);
    assert(info.uses_2d_tiles == 1u && info.tile_n_shift == 5u);

    /* 4. 1x1 + Tanh-Sigmoid */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_1x1, .nb26 = 8u, .b23_offs = b23_b, .nb23 = 4u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 2u,
        .fconsts = fc_tanh, .nfconsts = 3u, .float_ext_ops = ext_tanh, .nfloat_ext = 2u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 1);
    assert(info.conv_kind == GARNET_MPS_CONV_1X1 && info.epilogue == GARNET_MPS_EPI_BIAS_TANH_SIGMOID);

    /* 5. Stitched Bias + Residual -> buf4 */
    build_test_plan(&plan, slots_c, 7u);
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_kxk_s1, .nb26 = 12u, .b23_offs = b23_c, .nb23 = 7u,
        .mem_b26 = 5u, .mem_b23 = 4u, .tile_n_shift = 6u,
        .fconsts = fc_zero, .nfconsts = 1u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 1);
    assert(info.epilogue == GARNET_MPS_EPI_BIAS_RESIDUAL && info.out_slot == 4 && info.res_slot == 3);

    /* 6. Stitched Bias + ReLU + Residual(buf0) -> buf3 */
    build_test_plan(&plan, slots_d, 7u);
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_kxk_s1, .nb26 = 12u, .b23_offs = b23_d, .nb23 = 7u,
        .mem_b26 = 5u, .mem_b23 = 4u, .tile_n_shift = 6u,
        .fconsts = fc_zero, .nfconsts = 1u, .float_ext_ops = ext_relu, .nfloat_ext = 1u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 1);
    assert(info.epilogue == GARNET_MPS_EPI_BIAS_RELU_RES && info.out_slot == 3 && info.res_slot == 0);

    /* Fail-closed rejections */
    build_test_plan(&plan, slots_b, 6u);

    /* FP16 rejected */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_1x1, .nb26 = 8u, .b23_offs = b23_b, .nb23 = 4u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u, .float_width = 16u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);

    /* Unknown buf26 offset (dilation +56) rejected */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_unknown_off, .nb26 = 11u, .b23_offs = b23_b, .nb23 = 4u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);

    /* PixelShuffle buf23 offsets (416..428) rejected */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_kxk_s1, .nb26 = 12u, .b23_offs = b23_pixsh, .nb23 = 8u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);

    /* Incomplete buf23 strides (missing 276, 280) rejected */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_1x1, .nb26 = 8u, .b23_offs = b23_short, .nb23 = 2u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);

    /* Unknown float constant (LeakyReLU 0.2) rejected */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_1x1, .nb26 = 8u, .b23_offs = b23_b, .nb23 = 4u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u, .fconsts = fc_lrelu, .nfconsts = 2u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);

    /* Unknown OpExtInst (Exp) rejected */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_1x1, .nb26 = 8u, .b23_offs = b23_b, .nb23 = 4u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u,
        .float_ext_ops = ext_exp, .nfloat_ext = 1u,
    });
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);

    /* OpFSub / OpAtomic / OpFunctionCall / extra OpFMul (fmul_count == 2 on pure BIAS) rejected */
    const uint16_t bad_ops[] = { GMPS_SPV_OP_FSUB, GMPS_SPV_OP_FDIV, GMPS_SPV_OP_ATOMIC_MIN, GMPS_SPV_OP_FUNC_CALL, GMPS_SPV_OP_FMUL };
    for (size_t i = 0u; i < sizeof(bad_ops) / sizeof(bad_ops[0]); ++i) {
        build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
            .b26_offs = b26_1x1, .nb26 = 8u, .b23_offs = b23_b, .nb23 = 4u,
            .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u, .extra_bad_op = bad_ops[i],
        });
        assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);
    }

    /* Bindless or non-wave32 bind_plan rejected */
    build_synth_conv_spv(&spv, &(synth_spv_cfg_t){
        .b26_offs = b26_1x1, .nb26 = 8u, .b23_offs = b23_b, .nb23 = 4u,
        .mem_b26 = 4u, .mem_b23 = 3u, .tile_n_shift = 6u,
    });
    plan.uses_bindless_heap = 1u;
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);
    plan.uses_bindless_heap = 0u;
    plan.stages[0].required_subgroup_size = 64u;
    assert(garnet_mps_wmma_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan, spv.w, spv.n, &info) == 0);
}

static void test_dispatch_param_validator_and_fail_closed(void) {
    garnet_mps_wmma_kernel_info_t ki = {
        .eligible = 1u,
        .conv_kind = GARNET_MPS_CONV_KXK_STRIDE1,
        .epilogue = GARNET_MPS_EPI_BIAS_RELU,
        .has_buf23 = 1u,
        .uses_2d_tiles = 0u,
        .tile_n_shift = 6u, /* tileN = 64 */
        .src_slot = 29, .wt_slot = 28, .out_slot = 3, .bias_slot = 2, .res_slot = -1,
        .buf23_min_bytes = 284u,
    };

    uint8_t b26[180], b23[288];
    memset(b26, 0, sizeof(b26));
    memset(b23, 0, sizeof(b23));

    const uint32_t ic = 32u, oc = 64u, w = 32u, h = 32u, kw = 3u, kh = 3u;
    put_u32_le(b26, 0u, ic);
    put_u32_le(b26, 4u, oc);
    put_u32_le(b26, 8u, ic);
    put_u32_le(b26, 16u, oc);
    put_u32_le(b26, 24u, w);
    put_u32_le(b26, 28u, h);
    put_u32_le(b26, 32u, w);
    put_u32_le(b26, 36u, h);
    put_u32_le(b26, 40u, kw);
    put_u32_le(b26, 44u, kh);
    put_u32_le(b26, 48u, ic * oc);
    put_i32_le(b26, 64u, -1);
    put_i32_le(b26, 68u, -1);
    put_u32_le(b26, 144u, (w * h + 31u) / 32u); /* tilesPerBatch = 32 */

    put_u32_le(b23, 192u, 1u);
    put_u32_le(b23, 272u, 1u);
    put_u32_le(b23, 276u, oc);
    put_u32_le(b23, 280u, w * oc);

    garnet_mps_wmma_dispatch_in_t din = {
        .buf26 = b26, .buf26_len = sizeof(b26),
        .buf23 = b23, .buf23_len = sizeof(b23),
        .orig_grid_y = 1u, .orig_grid_z = 32u,
        .src_off = 4u,  .src_len = 4u + (uint64_t)h * w * ic * 4u,
        .wt_off  = 12u, .wt_len  = 12u + (uint64_t)kh * kw * ic * oc * 4u,
        .out_off = 8u,  .out_len = 8u + (uint64_t)h * w * oc * 4u,
        .bias_off = 0u, .bias_len = oc * 4u,
        .src_id = 1u, .wt_id = 2u, .out_id = 3u, .bias_id = 4u,
        .min_ssbo_align = 16u,
    };

    garnet_mps_wmma_dispatch_out_t dout;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &din, &dout) == 1);
    assert(dout.grid_x == (w * h + 63u) / 64u);
    assert(dout.grid_y == 1u && dout.grid_z == 1u);
    assert(dout.spec_split_bf16 == 1u);
    assert(dout.spec_conv_path == GARNET_MPS_CONV_PATH_KXK_IC16);
    assert(dout.spec_epilogue == GARNET_MPS_EPI_BIAS_RELU);
    assert(dout.src_desc_off == 0u && dout.pc.src_base_el == 1u);
    assert(dout.wt_desc_off  == 0u && dout.pc.wt_base_el  == 3u);
    assert(dout.out_desc_off == 0u && dout.pc.out_base_el == 2u);

    /* Kill-switch OFF -> fail closed */
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_OFF, &din, &dout) == 0);

    /* Batch N > 1 (orig_grid_z > tilesPerBatch) -> fail closed */
    garnet_mps_wmma_dispatch_in_t bad = din;
    bad.orig_grid_z = 33u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* OC / grid_y mismatch -> fail closed */
    bad = din; bad.orig_grid_y = 2u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* Output aliasing input/weights/bias -> fail closed */
    bad = din; bad.out_id = bad.src_id;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
    bad = din; bad.out_id = bad.wt_id;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
    bad = din; bad.out_id = bad.bias_id;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* Buffer bounds overflow -> fail closed */
    bad = din; bad.src_len -= 4u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
    bad = din; bad.wt_len -= 4u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
    bad = din; bad.out_len -= 4u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
    bad = din; bad.bias_len -= 4u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* Unaligned byte offset -> fail closed */
    bad = din; bad.src_off = 2u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* Short buf26 / buf23 -> fail closed */
    bad = din; bad.buf26_len = 172u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
    bad = din; bad.buf23_len = 280u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* Tiny layer (OC = 3) skipped in production (allow_small=0), allowed in test (allow_small=1) */
    uint8_t b26_tiny[180];
    memcpy(b26_tiny, b26, sizeof(b26));
    put_u32_le(b26_tiny, 4u, 3u);
    bad = din; bad.buf26 = b26_tiny;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
    bad.allow_small = 1u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 1);

    /* First RGB layer (IC = 3, 3x3 -> K_total = 27 >= 16) qualifies via KXK_GEN! */
    uint8_t b26_rgb[180];
    memcpy(b26_rgb, b26, sizeof(b26));
    put_u32_le(b26_rgb, 0u, 3u);
    put_u32_le(b26_rgb, 8u, 3u);
    put_u32_le(b26_rgb, 48u, 3u * oc);
    bad = din; bad.buf26 = b26_rgb;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 1);
    assert(dout.spec_conv_path == GARNET_MPS_CONV_PATH_KXK_GEN && dout.pc.k_total == 27u);

    /* Broadcast (zero) and overlapping output strides -> fail closed */
    uint8_t b23_bad[288];
    memcpy(b23_bad, b23, sizeof(b23));
    put_u32_le(b23_bad, 272u, 0u); /* out_stride_c == 0 with oc == 64 */
    bad = din; bad.buf23 = b23_bad;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    memcpy(b23_bad, b23, sizeof(b23));
    put_u32_le(b23_bad, 276u, 0u); /* out_stride_x == 0 with out_w == 32 */
    bad = din; bad.buf23 = b23_bad;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    memcpy(b23_bad, b23, sizeof(b23));
    put_u32_le(b23_bad, 280u, 0u); /* out_stride_y == 0 with out_h == 32 */
    bad = din; bad.buf23 = b23_bad;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    memcpy(b23_bad, b23, sizeof(b23));
    put_u32_le(b23_bad, 276u, oc / 2u); /* overlapping out_stride_x < oc * out_stride_c */
    bad = din; bad.buf23 = b23_bad;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* Permuted non-overlapping NCHW output strides -> accepted */
    memcpy(b23_bad, b23, sizeof(b23));
    put_u32_le(b23_bad, 272u, w * h);
    put_u32_le(b23_bad, 276u, 1u);
    put_u32_le(b23_bad, 280u, w);
    bad = din; bad.buf23 = b23_bad;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 1);

    /* Residual aliasing checks (out_id == res_id): ONLY exact 1:1 in-place allowed */
    garnet_mps_wmma_kernel_info_t ki_res = ki;
    ki_res.epilogue = GARNET_MPS_EPI_BIAS_RESIDUAL;
    ki_res.out_slot = 4;
    ki_res.res_slot = 3;
    ki_res.buf23_min_bytes = 364u;
    uint8_t b23_res[368];
    memset(b23_res, 0, sizeof(b23_res));
    put_u32_le(b23_res, 192u, 1u);
    put_u32_le(b23_res, 272u, 1u);      /* res_stride_c */
    put_u32_le(b23_res, 276u, oc);      /* res_stride_x */
    put_u32_le(b23_res, 280u, w * oc);  /* res_stride_y */
    put_u32_le(b23_res, 352u, 1u);      /* out_stride_c */
    put_u32_le(b23_res, 356u, oc);      /* out_stride_x */
    put_u32_le(b23_res, 360u, w * oc);  /* out_stride_y */

    garnet_mps_wmma_dispatch_in_t din_res = din;
    din_res.buf23 = b23_res;
    din_res.buf23_len = sizeof(b23_res);
    din_res.res_id = din_res.out_id;
    din_res.res_off = din_res.out_off;
    din_res.res_len = din_res.out_len;
    /* Exact 1:1 in-place residual -> accepted */
    assert(garnet_mps_wmma_prepare_dispatch(&ki_res, GARNET_MPS_WMMA_FP32_SPLIT, &din_res, &dout) == 1);

    /* Same buffer with different offset -> fail closed */
    bad = din_res;
    bad.res_off = din_res.out_off + 4u;
    bad.res_len = din_res.out_len + 4u;
    assert(garnet_mps_wmma_prepare_dispatch(&ki_res, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* Same buffer with different/broadcast residual stride -> fail closed */
    uint8_t b23_res_bad[368];
    memcpy(b23_res_bad, b23_res, sizeof(b23_res));
    put_u32_le(b23_res_bad, 276u, 0u); /* res broadcast */
    bad = din_res; bad.buf23 = b23_res_bad;
    assert(garnet_mps_wmma_prepare_dispatch(&ki_res, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* Same buffer with both out and res broadcast -> fail closed (non-injective) */
    memcpy(b23_res_bad, b23_res, sizeof(b23_res));
    put_u32_le(b23_res_bad, 276u, 0u);
    put_u32_le(b23_res_bad, 356u, 0u);
    bad = din_res; bad.buf23 = b23_res_bad;
    assert(garnet_mps_wmma_prepare_dispatch(&ki_res, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);

    /* 32-bit SSBO element-index upper bound (prevent uint wraparound in shader) */
    uint64_t desc_off = 0ull;
    uint32_t base_el = 0u;
    assert(garnet_mps_align_buf_offset(0ull, UINT64_MAX, (uint64_t)UINT32_MAX + 1ull, 16u,
                                       &desc_off, &base_el) == 0);
    assert(garnet_mps_align_buf_offset(4ull, UINT64_MAX, (uint64_t)UINT32_MAX, 16u,
                                       &desc_off, &base_el) == 0);
    assert(garnet_mps_align_buf_offset(4ull, UINT64_MAX, (uint64_t)UINT32_MAX - 1ull, 16u,
                                       &desc_off, &base_el) == 1);
    assert(desc_off == 0ull && base_el == 1u);

    /* End-to-end huge-stride tensor exceeding 32-bit element index -> fail closed */
    memcpy(b23_bad, b23, sizeof(b23));
    put_u32_le(b23_bad, 280u, 0x10000000u); /* 31 * 0x10000000 > UINT32_MAX */
    bad = din;
    bad.buf23 = b23_bad;
    bad.out_len = 1ull << 40;
    assert(garnet_mps_wmma_prepare_dispatch(&ki, GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
}

static uint64_t rng_next(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    *s = x;
    return x;
}

static float rng_uniform(uint64_t *s, float lo, float hi) {
    const double u = (double)(rng_next(s) >> 11) * (1.0 / 9007199254740992.0);
    return (float)((double)lo + u * ((double)hi - (double)lo));
}

static void eval_fp32_ref(const garnet_mps_wmma_push_t *pc, const float *src, const float *wt,
                          const float *bias, const float *res, float *dst,
                          garnet_mps_epilogue_t epi) {
    for (uint32_t oy = 0u; oy < pc->out_h; ++oy) {
        for (uint32_t ox = 0u; ox < pc->out_w; ++ox) {
            for (uint32_t n = 0u; n < pc->oc; ++n) {
                float acc = 0.0f;
                for (uint32_t ky = 0u; ky < pc->kh; ++ky) {
                    const int32_t iy = (int32_t)(oy * pc->stride_y) + pc->pad_off_y + (int32_t)ky;
                    if (iy < 0 || iy >= (int32_t)pc->in_h) continue;
                    for (uint32_t kx = 0u; kx < pc->kw; ++kx) {
                        const int32_t ix = (int32_t)(ox * pc->stride_x) + pc->pad_off_x + (int32_t)kx;
                        if (ix < 0 || ix >= (int32_t)pc->in_w) continue;
                        const uint32_t spix = pc->src_base_el +
                            ((uint32_t)iy * pc->in_w + (uint32_t)ix) * pc->src_stride_x;
                        const uint32_t wtap = pc->wt_base_el + (ky * pc->kw + kx) * pc->wt_stride_k;
                        for (uint32_t c = 0u; c < pc->ic; ++c)
                            acc += src[spix + c] * wt[wtap + c * pc->wt_stride_ic + n];
                    }
                }
                float val = acc;
                if (epi == GARNET_MPS_EPI_BIAS) val = bias[pc->bias_base_el + n * pc->bias_stride_c] + val;
                else if (epi == GARNET_MPS_EPI_BIAS_RELU) {
                    float t = bias[pc->bias_base_el + n * pc->bias_stride_c] + val;
                    val = t > 0.0f ? t : 0.0f;
                } else if (epi == GARNET_MPS_EPI_BIAS_RELU6) {
                    float t = bias[pc->bias_base_el + n * pc->bias_stride_c] + val;
                    if (t < 0.0f) t = 0.0f;
                    if (t > 6.0f) t = 6.0f;
                    val = t;
                } else if (epi == GARNET_MPS_EPI_BIAS_RESIDUAL) {
                    float b = bias[pc->bias_base_el + n * pc->bias_stride_c];
                    float r = res[pc->res_base_el + n * pc->res_stride_c +
                                  ox * pc->res_stride_x + oy * pc->res_stride_y];
                    val = (b + val) + r;
                } else if (epi == GARNET_MPS_EPI_BIAS_RELU_RES) {
                    float b = bias[pc->bias_base_el + n * pc->bias_stride_c];
                    float r = res[pc->res_base_el + n * pc->res_stride_c +
                                  ox * pc->res_stride_x + oy * pc->res_stride_y];
                    float t = b + val;
                    val = r + (t > 0.0f ? t : 0.0f);
                } else if (epi == GARNET_MPS_EPI_BIAS_TANH_SIGMOID) {
                    float b = bias[pc->bias_base_el + n * pc->bias_stride_c];
                    float y = (b + val) * 0.5f;
                    if (y > 10.0f) y = 10.0f;
                    val = tanhf(y) * 0.5f + 0.5f;
                }
                dst[pc->out_base_el + n * pc->out_stride_c +
                    ox * pc->out_stride_x + oy * pc->out_stride_y] = val;
            }
        }
    }
}

static void test_bf16_split_fp32_accuracy_all_shapes(void) {
    static const struct {
        const char *label;
        uint32_t in_w, in_h, out_w, out_h, ic, oc, kw, kh, stride;
        int32_t pad_x, pad_y;
        garnet_mps_epilogue_t epi;
    } cases[] = {
        { "SR_1x1_64x64_none",      17u, 19u, 17u, 19u, 64u, 64u, 1u, 1u, 1u,  0,  0, GARNET_MPS_EPI_NONE },
        { "SR_1x1_64x64_bias",      17u, 19u, 17u, 19u, 64u, 64u, 1u, 1u, 1u,  0,  0, GARNET_MPS_EPI_BIAS },
        { "SR_3x3_rgb_3x32_relu",   19u, 17u, 19u, 17u,  3u, 32u, 3u, 3u, 1u, -1, -1, GARNET_MPS_EPI_BIAS_RELU },
        { "SR_3x3_64x64_res",       13u, 11u, 13u, 11u, 64u, 64u, 3u, 3u, 1u, -1, -1, GARNET_MPS_EPI_BIAS_RESIDUAL },
        { "SR_3x3_48x32_relures",   15u, 13u, 15u, 13u, 48u, 32u, 3u, 3u, 1u, -1, -1, GARNET_MPS_EPI_BIAS_RELU_RES },
        { "BB_3x3_s2_32x48_relu6",  21u, 23u, 11u, 12u, 32u, 48u, 3u, 3u, 2u, -1, -1, GARNET_MPS_EPI_BIAS_RELU6 },
        { "SR_1x1_64x3_tanhsig",    17u, 19u, 17u, 19u, 64u,  3u, 1u, 1u, 1u,  0,  0, GARNET_MPS_EPI_BIAS_TANH_SIGMOID },
        { "FT_3x3_24x32_relu",      17u, 15u, 17u, 15u, 24u, 32u, 3u, 3u, 1u, -1, -1, GARNET_MPS_EPI_BIAS_RELU },
    };

    uint64_t seed = 0x9e3779b97f4a7c15ull;
    for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
        const uint32_t in_w = cases[ci].in_w, in_h = cases[ci].in_h;
        const uint32_t out_w = cases[ci].out_w, out_h = cases[ci].out_h;
        const uint32_t ic = cases[ci].ic, oc = cases[ci].oc;
        const uint32_t kw = cases[ci].kw, kh = cases[ci].kh;

        const uint32_t src_base = 1u, wt_base = 2u, out_base = 3u, bias_base = 1u, res_base = 2u;
        const size_t n_src = src_base + (size_t)in_h * in_w * ic;
        const size_t n_wt  = wt_base  + (size_t)kh * kw * ic * oc;
        const size_t n_out = out_base + (size_t)out_h * out_w * oc;
        const size_t n_bias = bias_base + oc;
        const size_t n_res = res_base + (size_t)out_h * out_w * oc;

        float *src = calloc(n_src, sizeof(float));
        float *wt  = calloc(n_wt, sizeof(float));
        float *bias = calloc(n_bias, sizeof(float));
        float *res = calloc(n_res, sizeof(float));
        float *dst_ref = calloc(n_out, sizeof(float));
        float *dst_split = calloc(n_out, sizeof(float));
        float *dst_fast = calloc(n_out, sizeof(float));
        assert(src && wt && bias && res && dst_ref && dst_split && dst_fast);

        const float w_scale = 1.0f / sqrtf((float)(kw * kh * ic));
        for (size_t i = src_base; i < n_src; ++i) src[i] = rng_uniform(&seed, -1.0f, 1.0f);
        for (size_t i = wt_base;  i < n_wt;  ++i) wt[i]  = rng_uniform(&seed, -w_scale, w_scale);
        for (size_t i = bias_base; i < n_bias; ++i) bias[i] = rng_uniform(&seed, -0.25f, 0.25f);
        for (size_t i = res_base; i < n_res; ++i) res[i] = rng_uniform(&seed, -0.5f, 0.5f);

        garnet_mps_wmma_push_t pc = {
            .ic = ic, .oc = oc,
            .src_stride_x = ic, .wt_stride_ic = oc,
            .in_w = in_w, .in_h = in_h, .out_w = out_w, .out_h = out_h,
            .kw = kw, .kh = kh, .wt_stride_k = ic * oc,
            .stride_x = cases[ci].stride, .stride_y = cases[ci].stride,
            .pad_off_x = cases[ci].pad_x, .pad_off_y = cases[ci].pad_y,
            .src_base_el = src_base, .wt_base_el = wt_base, .out_base_el = out_base,
            .bias_base_el = bias_base, .res_base_el = res_base,
            .bias_stride_c = 1u,
            .out_stride_c = 1u, .out_stride_x = oc, .out_stride_y = out_w * oc,
            .res_stride_c = 1u, .res_stride_x = oc, .res_stride_y = out_w * oc,
            .k_total = kh * kw * ic, .m_total = out_w * out_h,
        };

        eval_fp32_ref(&pc, src, wt, bias, res, dst_ref, cases[ci].epi);
        garnet_mps_wmma_eval_host(&pc, src, wt, bias, res, dst_split, 1, cases[ci].epi);
        garnet_mps_wmma_eval_host(&pc, src, wt, bias, res, dst_fast, 0, cases[ci].epi);

        float max_abs_split = 0.0f, max_abs_fast = 0.0f;
        for (size_t i = out_base; i < n_out; ++i) {
            const float es = fabsf(dst_split[i] - dst_ref[i]);
            const float ef = fabsf(dst_fast[i] - dst_ref[i]);
            if (es > max_abs_split) max_abs_split = es;
            if (ef > max_abs_fast)  max_abs_fast  = ef;
        }
        /* Strict FP32 numerical accuracy guarantee: 3-term BF16-split < 1e-4 on all layers. */
        if (!(max_abs_split < 1e-4f)) {
            fprintf(stderr, "FAIL %s: max_abs_split=%.6e >= 1e-4\n", cases[ci].label, max_abs_split);
            abort();
        }
        /* Verify 3-term split beats 1-pass BF16 decisively on non-trivial K layers. */
        assert(max_abs_split * 20.0f < max_abs_fast || max_abs_fast < 1e-4f);

        free(src); free(wt); free(bias); free(res);
        free(dst_ref); free(dst_split); free(dst_fast);
    }
}

static void test_embedded_spv_header_integrity(void) {
    const size_t nwords = sizeof(garnet_mps_conv2d_wmma_spv) / sizeof(garnet_mps_conv2d_wmma_spv[0]);
    assert(nwords >= 64u);
    assert(garnet_mps_conv2d_wmma_spv[0] == GMPS_SPV_MAGIC);
    assert(garnet_mps_conv2d_wmma_spv[1] >= 0x00010500u);

    int cap_coop = 0, cap_bf16 = 0, cap_bf16_coop = 0, cap_vmm = 0;
    int has_local_128 = 0, n_load = 0, n_muladd = 0, n_store = 0;
    uint32_t spec_mask = 0u, bind_mask = 0u;

    size_t pos = 5u;
    while (pos < nwords) {
        const uint32_t hdr = garnet_mps_conv2d_wmma_spv[pos];
        const uint32_t wc = hdr >> 16u;
        const uint32_t op = hdr & 0xffffu;
        assert(wc >= 1u && pos + wc <= nwords);
        const uint32_t *ins = garnet_mps_conv2d_wmma_spv + pos;
        pos += wc;

        if (op == 17u /* OpCapability */ && wc == 2u) {
            if (ins[1] == 6022u) cap_coop = 1;
            if (ins[1] == 5116u) cap_bf16 = 1;
            if (ins[1] == 5118u) cap_bf16_coop = 1;
            if (ins[1] == 5345u) cap_vmm = 1;
        } else if (op == 16u /* OpExecutionMode */ && wc >= 6u && ins[2] == 17u /* LocalSize */) {
            if (ins[3] == 128u && ins[4] == 1u && ins[5] == 1u) has_local_128 = 1;
        } else if (op == 71u /* OpDecorate */ && wc == 4u) {
            if (ins[2] == 1u /* SpecId */ && ins[3] < 8u) spec_mask |= (1u << ins[3]);
            if (ins[2] == 33u /* Binding */ && ins[3] < 8u) bind_mask |= (1u << ins[3]);
        } else if (op == 4457u /* OpCooperativeMatrixLoadKHR */) {
            n_load++;
        } else if (op == 4459u /* OpCooperativeMatrixMulAddKHR */) {
            n_muladd++;
        } else if (op == 4458u /* OpCooperativeMatrixStoreKHR */) {
            n_store++;
        }
    }

    assert(cap_coop && cap_bf16 && cap_bf16_coop && cap_vmm);
    assert(has_local_128);
    assert(spec_mask == 0x7u);  /* SpecId 0, 1, 2 */
    assert(bind_mask == 0x1fu); /* Binding 0..4 */
    assert(n_load >= 8 && n_muladd >= 12 && n_store >= 4);
}

static void test_gemm_fp16_bf16_fp8_structural_and_numerical(void) {
    /* 1. Device cap gating across FP16, F1632, BF16, FP8 E4M3, FP8 E5M2 */
    rdna4dc_matrix_caps mc;
    memset(&mc, 0, sizeof(mc));
    mc.types = RDNA4DC_MATRIX_F16 | RDNA4DC_MATRIX_BF16 | RDNA4DC_MATRIX_F32 |
               RDNA4DC_MATRIX_E4M3 | RDNA4DC_MATRIX_E5M2;
    mc.count = 5u;
    mc.rows[0] = (rdna4dc_matrix_row){ .m_size = 16u, .n_size = 16u, .k_size = 16u, .subgroup = 1, .a_type = RDNA4DC_MATRIX_F16,  .b_type = RDNA4DC_MATRIX_F16,  .c_type = RDNA4DC_MATRIX_F16, .result_type = RDNA4DC_MATRIX_F16, .saturating = 0 };
    mc.rows[1] = (rdna4dc_matrix_row){ .m_size = 16u, .n_size = 16u, .k_size = 16u, .subgroup = 1, .a_type = RDNA4DC_MATRIX_F16,  .b_type = RDNA4DC_MATRIX_F16,  .c_type = RDNA4DC_MATRIX_F32, .result_type = RDNA4DC_MATRIX_F32, .saturating = 0 };
    mc.rows[2] = (rdna4dc_matrix_row){ .m_size = 16u, .n_size = 16u, .k_size = 16u, .subgroup = 1, .a_type = RDNA4DC_MATRIX_BF16, .b_type = RDNA4DC_MATRIX_BF16, .c_type = RDNA4DC_MATRIX_F32, .result_type = RDNA4DC_MATRIX_F32, .saturating = 0 };
    mc.rows[3] = (rdna4dc_matrix_row){ .m_size = 16u, .n_size = 16u, .k_size = 16u, .subgroup = 1, .a_type = RDNA4DC_MATRIX_E4M3, .b_type = RDNA4DC_MATRIX_E4M3, .c_type = RDNA4DC_MATRIX_F32, .result_type = RDNA4DC_MATRIX_F32, .saturating = 0 };
    mc.rows[4] = (rdna4dc_matrix_row){ .m_size = 16u, .n_size = 16u, .k_size = 16u, .subgroup = 1, .a_type = RDNA4DC_MATRIX_E5M2, .b_type = RDNA4DC_MATRIX_E5M2, .c_type = RDNA4DC_MATRIX_F32, .result_type = RDNA4DC_MATRIX_F32, .saturating = 0 };

    assert(garnet_mps_gemm_device_caps_ok(&mc, GARNET_MPS_GEMM_FP16,     1, 1, 32u, 64u, 1, 1, 1, 256u) == 1);
    assert(garnet_mps_gemm_device_caps_ok(&mc, GARNET_MPS_GEMM_F1632,    1, 1, 32u, 64u, 1, 1, 1, 256u) == 1);
    assert(garnet_mps_gemm_device_caps_ok(&mc, GARNET_MPS_GEMM_BF16,     1, 1, 32u, 64u, 1, 1, 1, 256u) == 1);
    assert(garnet_mps_gemm_device_caps_ok(&mc, GARNET_MPS_GEMM_FP8_E4M3, 1, 1, 32u, 64u, 1, 1, 1, 256u) == 1);
    assert(garnet_mps_gemm_device_caps_ok(&mc, GARNET_MPS_GEMM_FP8_E5M2, 1, 1, 32u, 64u, 1, 1, 1, 256u) == 1);
    /* Fail-closed when shader_float8 or shader_bfloat16 feature is absent */
    assert(garnet_mps_gemm_device_caps_ok(&mc, GARNET_MPS_GEMM_FP8_E4M3, 1, 1, 32u, 64u, 1, 1, 0, 256u) == 0);
    assert(garnet_mps_gemm_device_caps_ok(&mc, GARNET_MPS_GEMM_FP8_E5M2, 1, 1, 32u, 64u, 1, 1, 0, 256u) == 0);
    assert(garnet_mps_gemm_device_caps_ok(&mc, GARNET_MPS_GEMM_BF16,     1, 1, 32u, 64u, 1, 0, 1, 256u) == 0);

    /* 2. Structural recognition of MPSMatrixMultiplication & MPSNDArrayMatrixMultiplication */
    const uint32_t slots5[5] = { 0u, 1u, 2u, 3u, 4u };
    rdna4x_v4_bind_plan_t plan5;
    build_test_plan(&plan5, slots5, 5u);

    const uint32_t valid_spv[5] = { GMPS_SPV_MAGIC, 0x00010500u, 0u, 16u, 0u };
    const struct {
        const char *name;
        garnet_mps_gemm_dtype_t dtype;
        uint8_t ta, tb, nd, out_f32;
    } mcases[] = {
        { "f16MatrixMultiplyNN",                      GARNET_MPS_GEMM_FP16,     0u, 0u, 0u, 0u },
        { "f1632MatrixMultiplyNT_Unaligned",          GARNET_MPS_GEMM_F1632,    0u, 1u, 0u, 1u },
        { "bf16MatrixMultiplyTN",                     GARNET_MPS_GEMM_BF16,     1u, 0u, 0u, 0u },
        { "fp8e4m3MatrixMultiplyTT",                  GARNET_MPS_GEMM_FP8_E4M3, 1u, 1u, 0u, 1u },
        { "fp8e5m2MatrixMultiplyNN",                  GARNET_MPS_GEMM_FP8_E5M2, 0u, 0u, 0u, 1u },
        { "MPSNDArrayMatrixMultiplication_fp16_NT",   GARNET_MPS_GEMM_FP16,     0u, 1u, 1u, 0u },
        { "MPSNDArrayMatrixMultiplication_bf16_NN",   GARNET_MPS_GEMM_BF16,     0u, 0u, 1u, 0u },
        { "MPSNDArrayMatrixMultiplication_fp8e4m3_TN",GARNET_MPS_GEMM_FP8_E4M3, 1u, 0u, 1u, 1u },
    };
    for (size_t i = 0u; i < sizeof(mcases) / sizeof(mcases[0]); ++i) {
        garnet_mps_gemm_kernel_info_t gi;
        assert(garnet_mps_gemm_match_spv(mcases[i].name, &plan5, valid_spv, 5u, &gi) == 1);
        assert(gi.eligible == 1u && gi.dtype == mcases[i].dtype);
        assert(gi.trans_a == mcases[i].ta && gi.trans_b == mcases[i].tb);
        assert(gi.is_ndarray == mcases[i].nd && gi.out_is_f32 == mcases[i].out_f32);
    }

    /* Fail-closed structural rejections */
    garnet_mps_gemm_kernel_info_t bad_gi;
    assert(garnet_mps_gemm_match_spv("f16MatrixMultiplyXX", &plan5, valid_spv, 5u, &bad_gi) == 0);
    assert(garnet_mps_gemm_match_spv("unknownKernelNN", &plan5, valid_spv, 5u, &bad_gi) == 0);
    rdna4x_v4_bind_plan_t bad_plan = plan5;
    bad_plan.uses_bindless_heap = 1u;
    assert(garnet_mps_gemm_match_spv("f16MatrixMultiplyNN", &bad_plan, valid_spv, 5u, &bad_gi) == 0);
    const uint32_t atomic_spv[6] = { GMPS_SPV_MAGIC, 0x00010500u, 0u, 16u, 0u, (1u << 16u) | GMPS_SPV_OP_ATOMIC_MIN };
    assert(garnet_mps_gemm_match_spv("f16MatrixMultiplyNN", &plan5, atomic_spv, 6u, &bad_gi) == 0);

    /* 3. Dispatch validation & fail-closed checks + numerical reference across FP16/BF16/FP8 E4M3/E5M2 */
    const garnet_mps_gemm_dtype_t dtypes[4] = {
        GARNET_MPS_GEMM_FP16,
        GARNET_MPS_GEMM_BF16,
        GARNET_MPS_GEMM_FP8_E4M3,
        GARNET_MPS_GEMM_FP8_E5M2,
    };
    const float tol[4] = { 5e-3f, 5e-2f, 3.5e-1f, 1.0f };
    const float qtol[4] = { 2e-3f, 1e-5f, 1e-5f, 1e-5f };
    const char *names[4] = {
        "f16MatrixMultiplyNT", "bf16MatrixMultiplyNN",
        "fp8e4m3MatrixMultiplyTN", "fp8e5m2MatrixMultiplyTT"
    };

    for (size_t di = 0u; di < 4u; ++di) {
        garnet_mps_gemm_kernel_info_t gi;
        assert(garnet_mps_gemm_match_spv(names[di], &plan5, valid_spv, 5u, &gi) == 1);

        const uint32_t M = 24u, N = 20u, K = 32u;
        const uint32_t elem_in = (dtypes[di] == GARNET_MPS_GEMM_FP8_E4M3 || dtypes[di] == GARNET_MPS_GEMM_FP8_E5M2) ? 1u : 2u;
        const uint32_t elem_out = gi.out_is_f32 ? 4u : 2u;
        const uint32_t a_rows = gi.trans_a ? K : M, a_cols = gi.trans_a ? M : K;
        const uint32_t b_rows = gi.trans_b ? N : K, b_cols = gi.trans_b ? K : N;

        garnet_mps_gemm_dispatch_in_t din;
        memset(&din, 0, sizeof(din));
        din.m = M; din.n = N; din.k = K;
        din.lda_bytes = a_cols * elem_in;
        din.ldb_bytes = b_cols * elem_in;
        din.ldc_bytes = N * elem_out;
        din.ldd_bytes = N * elem_out;
        din.alpha = 1.25f; din.beta = 0.5f; din.batch = 1u;
        din.a_len = (uint64_t)a_rows * din.lda_bytes;
        din.b_len = (uint64_t)b_rows * din.ldb_bytes;
        din.c_len = (uint64_t)M * din.ldc_bytes;
        din.d_len = (uint64_t)M * din.ldd_bytes;
        din.a_id = 1u; din.b_id = 2u; din.c_id = 3u; din.d_id = 4u;
        din.min_ssbo_align = 16u;

        garnet_mps_gemm_dispatch_out_t dout;
        assert(garnet_mps_gemm_prepare_dispatch(&gi, &din, &dout) == 1);
        assert(dout.grid_x == 1u && dout.grid_y == 1u && dout.grid_z == 1u);

        /* Fail-closed checks: read-only D, aliased D==A, tiny M<16 without allow_small, OOB */
        garnet_mps_gemm_dispatch_in_t bad = din; bad.d_read_only = 1u;
        assert(garnet_mps_gemm_prepare_dispatch(&gi, &bad, &dout) == 0);
        bad = din; bad.d_id = bad.a_id;
        assert(garnet_mps_gemm_prepare_dispatch(&gi, &bad, &dout) == 0);
        bad = din; bad.m = 8u;
        assert(garnet_mps_gemm_prepare_dispatch(&gi, &bad, &dout) == 0);
        bad = din; bad.d_len -= elem_out;
        assert(garnet_mps_gemm_prepare_dispatch(&gi, &bad, &dout) == 0);

        /* Re-prepare valid plan and run numerical accuracy comparison vs IEEE FP32 reference */
        assert(garnet_mps_gemm_prepare_dispatch(&gi, &din, &dout) == 1);
        float *A = (float *)calloc((size_t)a_rows * a_cols, sizeof(float));
        float *B = (float *)calloc((size_t)b_rows * b_cols, sizeof(float));
        float *C = (float *)calloc((size_t)M * N, sizeof(float));
        float *D_wmma = (float *)calloc((size_t)M * N, sizeof(float));
        float *D_ref  = (float *)calloc((size_t)M * N, sizeof(float));
        assert(A && B && C && D_wmma && D_ref);

        uint32_t rng = 0x12345678u + (uint32_t)di * 97u;
        for (size_t i = 0u; i < (size_t)a_rows * a_cols; ++i) {
            rng = rng * 1664525u + 1013904223u;
            A[i] = ((float)((int32_t)(rng >> 16u) % 64 - 32)) * 0.03125f;
        }
        for (size_t i = 0u; i < (size_t)b_rows * b_cols; ++i) {
            rng = rng * 1664525u + 1013904223u;
            B[i] = ((float)((int32_t)(rng >> 16u) % 64 - 32)) * 0.03125f;
        }
        for (size_t i = 0u; i < (size_t)M * N; ++i) {
            rng = rng * 1664525u + 1013904223u;
            C[i] = ((float)((int32_t)(rng >> 16u) % 32 - 16)) * 0.0625f;
        }

        garnet_mps_gemm_eval_host(&dout, A, B, C, D_wmma);
        for (uint32_t r = 0u; r < M; ++r) {
            for (uint32_t c = 0u; c < N; ++c) {
                double acc = 0.0;
                double qacc = 0.0;
                for (uint32_t kk = 0u; kk < K; ++kk) {
                    const uint32_t ai = gi.trans_a ? (kk * a_cols + r) : (r * a_cols + kk);
                    const uint32_t bi = gi.trans_b ? (c * b_cols + kk) : (kk * b_cols + c);
                    acc += (double)A[ai] * (double)B[bi];
                    qacc += (double)garnet_mps_quantize_dtype(A[ai], dtypes[di]) *
                            (double)garnet_mps_quantize_dtype(B[bi], dtypes[di]);
                }
                D_ref[r * N + c] = (float)((double)din.alpha * acc + (double)din.beta * (double)C[r * N + c]);
                float d_qref = (float)((double)din.alpha * qacc + (double)din.beta * (double)C[r * N + c]);
                assert(fabsf(D_wmma[r * N + c] - d_qref) < qtol[di]);
                float err = fabsf(D_wmma[r * N + c] - D_ref[r * N + c]);
                assert(err < tol[di]);
            }
        }
        free(A); free(B); free(C); free(D_wmma); free(D_ref);
    }

    /* Exact FP8 round-trip sanity on clean representable powers/values */
    assert(fabsf(garnet_mps_fp8_e4m3_to_f32(garnet_mps_f32_to_fp8_e4m3_rne(1.5f)) - 1.5f) == 0.0f);
    assert(fabsf(garnet_mps_fp8_e4m3_to_f32(garnet_mps_f32_to_fp8_e4m3_rne(-448.0f)) - (-448.0f)) == 0.0f);
    assert(fabsf(garnet_mps_fp8_e5m2_to_f32(garnet_mps_f32_to_fp8_e5m2_rne(-2.5f)) - (-2.5f)) == 0.0f);
    assert(fabsf(garnet_mps_f16_to_f32(garnet_mps_f32_to_f16_rne(3.25f)) - 3.25f) == 0.0f);
}

static void test_nchw_conv2d_structural_and_numerical(void) {
    const uint32_t amd_slots[5] = { 2u, 26u, 27u, 28u, 29u };
    rdna4x_v4_bind_plan_t plan_amd;
    build_test_plan(&plan_amd, amd_slots, 5u);

    const uint32_t valid_f32_spv[5] = { GMPS_SPV_MAGIC, 0x00010500u, 0u, 16u, 0u };
    const uint32_t valid_f16_spv[8] = {
        GMPS_SPV_MAGIC, 0x00010500u, 0u, 16u, 0u,
        (3u << 16u) | GMPS_SPV_OP_TYPE_FLOAT, 5u, 16u
    };

    /* 1. Structural recognition: FP32 NCHW, FP16 NCHW (from SPIR-V), BF16 NCHW, Winograd NCHW */
    garnet_mps_nchw_kernel_info_t ni_f32, ni_f16, ni_bf16, ni_wino;
    assert(garnet_mps_nchw_match_spv(GARNET_MPS_WMMA_NCHW_KERNEL_NAME, &plan_amd, valid_f32_spv, 5u, &ni_f32) == 1);
    assert(ni_f32.eligible && ni_f32.dtype == GARNET_MPS_NCHW_FP32 && ni_f32.bias_slot == 2);
    assert(garnet_mps_nchw_match_spv(GARNET_MPS_WMMA_NCHW_KERNEL_NAME, &plan_amd, valid_f16_spv, 8u, &ni_f16) == 1);
    assert(ni_f16.eligible && ni_f16.dtype == GARNET_MPS_NCHW_FP16);
    assert(garnet_mps_nchw_match_spv("MPSGraphConvolution2D_NCHW_bf16", &plan_amd, valid_f32_spv, 5u, &ni_bf16) == 1);
    assert(ni_bf16.eligible && ni_bf16.dtype == GARNET_MPS_NCHW_BF16);
    assert(garnet_mps_nchw_match_spv("ndArrayWinogradAMD_NCHW_fp16", &plan_amd, valid_f16_spv, 8u, &ni_wino) == 1);
    assert(ni_wino.eligible && ni_wino.is_winograd == 1u && ni_wino.dtype == GARNET_MPS_NCHW_FP16);

    /* Fail-closed rejection on NHWC name */
    garnet_mps_nchw_kernel_info_t bad_ni;
    assert(garnet_mps_nchw_match_spv(GARNET_MPS_WMMA_KERNEL_NAME, &plan_amd, valid_f32_spv, 5u, &bad_ni) == 0);

    /* 2. Dispatch parameter validation & numerical reference across FP32 BF16-split, FP16, BF16 */
    const garnet_mps_nchw_kernel_info_t *kis[3] = { &ni_f32, &ni_f16, &ni_bf16 };
    const float tols[3] = { 1e-4f, 5e-3f, 8e-2f };

    for (size_t ci = 0u; ci < 3u; ++ci) {
        const uint32_t batch = 2u, ic = 16u, oc = 16u, in_h = 8u, in_w = 8u;
        const uint32_t kh = 3u, kw = 3u, sy = 2u, sx = 2u;
        const int32_t py = 1, px = 1;
        const uint32_t out_h = 4u, out_w = 4u;
        const uint32_t eb = (kis[ci]->dtype == GARNET_MPS_NCHW_FP32) ? 4u : 2u;

        garnet_mps_nchw_dispatch_in_t din;
        memset(&din, 0, sizeof(din));
        din.batch = batch; din.ic = ic; din.oc = oc;
        din.in_h = in_h; din.in_w = in_w; din.out_h = out_h; din.out_w = out_w;
        din.kh = kh; din.kw = kw; din.stride_y = sy; din.stride_x = sx;
        din.dilation_y = 1u; din.dilation_x = 1u;
        din.pad_y = py; din.pad_x = px; din.groups = 1u;
        din.src_len  = (uint64_t)batch * ic * in_h * in_w * eb;
        din.wt_len   = (uint64_t)oc * ic * kh * kw * eb;
        din.out_len  = (uint64_t)batch * oc * out_h * out_w * eb;
        din.bias_len = (uint64_t)oc * eb;
        din.src_id = 10u; din.wt_id = 11u; din.out_id = 12u; din.bias_id = 13u;
        din.min_ssbo_align = 16u;

        garnet_mps_nchw_dispatch_out_t dout;
        assert(garnet_mps_nchw_prepare_dispatch(kis[ci], GARNET_MPS_WMMA_FP32_SPLIT, &din, &dout) == 1);
        assert(dout.grid_x == 1u && dout.grid_y == 1u && dout.grid_z == batch);

        /* Fail-closed: groups != 1, read-only output, aliasing output==src, FP32 with mode OFF */
        garnet_mps_nchw_dispatch_in_t bad = din; bad.groups = 2u;
        assert(garnet_mps_nchw_prepare_dispatch(kis[ci], GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
        bad = din; bad.out_read_only = 1u;
        assert(garnet_mps_nchw_prepare_dispatch(kis[ci], GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
        bad = din; bad.out_id = bad.src_id;
        assert(garnet_mps_nchw_prepare_dispatch(kis[ci], GARNET_MPS_WMMA_FP32_SPLIT, &bad, &dout) == 0);
        if (kis[ci]->dtype == GARNET_MPS_NCHW_FP32) {
            assert(garnet_mps_nchw_prepare_dispatch(kis[ci], GARNET_MPS_WMMA_OFF, &din, &dout) == 0);
        }

        assert(garnet_mps_nchw_prepare_dispatch(kis[ci], GARNET_MPS_WMMA_FP32_SPLIT, &din, &dout) == 1);
        const size_t nsrc = (size_t)batch * ic * in_h * in_w;
        const size_t nwt  = (size_t)oc * ic * kh * kw;
        const size_t nout = (size_t)batch * oc * out_h * out_w;
        float *src  = (float *)calloc(nsrc, sizeof(float));
        float *wt   = (float *)calloc(nwt, sizeof(float));
        float *bias = (float *)calloc(oc, sizeof(float));
        float *dst  = (float *)calloc(nout, sizeof(float));
        assert(src && wt && bias && dst);

        uint32_t rng = 0x51525354u + (uint32_t)ci * 131u;
        for (size_t i = 0u; i < nsrc; ++i) {
            rng = rng * 1664525u + 1013904223u;
            src[i] = ((float)((int32_t)(rng >> 16u) % 128 - 64)) * 0.015625f;
        }
        for (size_t i = 0u; i < nwt; ++i) {
            rng = rng * 1664525u + 1013904223u;
            wt[i] = ((float)((int32_t)(rng >> 16u) % 128 - 64)) * 0.015625f;
        }
        for (uint32_t i = 0u; i < oc; ++i) bias[i] = 0.05f * (float)(i & 7u) - 0.15f;

        garnet_mps_nchw_eval_host(&dout, src, wt, bias, dst);
        for (uint32_t n = 0u; n < batch; ++n) {
            for (uint32_t o = 0u; o < oc; ++o) {
                for (uint32_t oy = 0u; oy < out_h; ++oy) {
                    for (uint32_t ox = 0u; ox < out_w; ++ox) {
                        double ref = (double)bias[o];
                        for (uint32_t c = 0u; c < ic; ++c) {
                            for (uint32_t ky = 0u; ky < kh; ++ky) {
                                int32_t iy = (int32_t)(oy * sy) - py + (int32_t)ky;
                                if (iy < 0 || iy >= (int32_t)in_h) continue;
                                for (uint32_t kx = 0u; kx < kw; ++kx) {
                                    int32_t ix = (int32_t)(ox * sx) - px + (int32_t)kx;
                                    if (ix < 0 || ix >= (int32_t)in_w) continue;
                                    size_t si = (((size_t)n * ic + c) * in_h + (size_t)iy) * in_w + (size_t)ix;
                                    size_t wi = (((size_t)o * ic + c) * kh + ky) * kw + kx;
                                    ref += (double)src[si] * (double)wt[wi];
                                }
                            }
                        }
                        size_t di = (((size_t)n * oc + o) * out_h + oy) * out_w + ox;
                        assert(fabsf(dst[di] - (float)ref) < tols[ci]);
                    }
                }
            }
        }
        free(src); free(wt); free(bias); free(dst);
    }
}

int main(void) {
    test_env_mode_and_caps();
    test_spv_recognizer_and_fail_closed();
    test_dispatch_param_validator_and_fail_closed();
    test_bf16_split_fp32_accuracy_all_shapes();
    test_embedded_spv_header_integrity();
    test_gemm_fp16_bf16_fp8_structural_and_numerical();
    test_nchw_conv2d_structural_and_numerical();
    printf("test-mps-wmma: PASS (mode/caps, SPIR-V matcher, fail-closed, BF16-split FP32 < 1e-4, FP16/BF16/FP8 GEMM, NCHW Conv2D, SPV header)\n");
    return 0;
}
