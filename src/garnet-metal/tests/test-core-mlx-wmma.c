/*
 * test-core-mlx-wmma.c - ASan+UBSan unit and fail-closed contract tests for
 * MLX Metal 3 dense FP16/BF16 GEMM (`steel_gemm_fused_*`) native GFX12 WMMA
 * recognizer, policy, dispatch planner, and embedded SPIR-V headers.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "core/gm_mlx_wmma.h"
#include "mlx-wmma/garnet_mlx_wmma_spv.h"

static rdna4x_v4_bind_plan_t make_mlx_plan(uint32_t slot_mask) {
    rdna4x_v4_bind_plan_t p;
    memset(&p, 0, sizeof(p));
    p.nstages = 1u;
    p.stages[0].stage = RDNA4X_V4_STAGE_KERNEL;
    p.stages[0].required_subgroup_size = 32u;
    p.stages[0].argument_table_size = 0u;
    uint32_t b = 0u;
    for (uint32_t s = 0u; s < 31u; ++s) {
        if ((slot_mask >> s) & 1u) {
            p.set0[b].binding = b;
            p.set0[b].vk_type = 7u; /* VK_DESCRIPTOR_TYPE_STORAGE_BUFFER */
            p.set0[b].count = 1u;
            p.set0[b].slot_stage = RDNA4X_V4_STAGE_KERNEL;
            p.set0[b].slot_index = s;
            p.set0[b].source_kind = RDNA4X_V4_SET0_SRC_BUFFER;
            b++;
        }
    }
    p.nset0 = b;
    return p;
}

static gm_mlx_gemm_params_t make_params(
    int32_t M, int32_t N, int32_t K,
    int32_t lda, int32_t ldb, int32_t ldd,
    int32_t bm, int32_t bn, int32_t bk,
    int32_t swizzle_log, int32_t batch_ndim,
    int64_t bsa, int64_t bsb, int64_t bsd) {
    gm_mlx_gemm_params_t g;
    memset(&g, 0, sizeof(g));
    g.M = M;
    g.N = N;
    g.K = K;
    g.lda = lda;
    g.ldb = ldb;
    g.ldd = ldd;
    g.tiles_n = (N + bn - 1) / bn;
    g.tiles_m = (M + bm - 1) / bm;
    g.batch_stride_a = bsa;
    g.batch_stride_b = bsb;
    g.batch_stride_d = bsd;
    g.swizzle_log = swizzle_log;
    g.gemm_k_iterations_aligned = K / bk;
    g.batch_ndim = batch_ndim;
    return g;
}

static void test_policy_and_caps(void) {
    /* Default ON outside WindowServer; GARNET_MLX_WMMA=0 disables; WS always OFF. */
    assert(gm_mlx_wmma_parse_enabled(false, NULL) == true);
    assert(gm_mlx_wmma_parse_enabled(false, "") == true);
    assert(gm_mlx_wmma_parse_enabled(false, "1") == true);
    assert(gm_mlx_wmma_parse_enabled(false, "0") == false);
    assert(gm_mlx_wmma_parse_enabled(false, "off") == false);
    assert(gm_mlx_wmma_parse_enabled(false, "false") == false);
    assert(gm_mlx_wmma_parse_enabled(false, "no") == false);
    assert(gm_mlx_wmma_parse_enabled(true, NULL) == false);
    assert(gm_mlx_wmma_parse_enabled(true, "1") == false);

    rdna4dc_matrix_caps mcaps;
    memset(&mcaps, 0, sizeof(mcaps));
    mcaps.count = 2u;
    mcaps.types = RDNA4DC_MATRIX_F16 | RDNA4DC_MATRIX_BF16 | RDNA4DC_MATRIX_F32;
    mcaps.rows[0] = (rdna4dc_matrix_row){
        16u, 16u, 16u, 1, RDNA4DC_MATRIX_F16, RDNA4DC_MATRIX_F16, RDNA4DC_MATRIX_F32, RDNA4DC_MATRIX_F32, 0
    };
    mcaps.rows[1] = (rdna4dc_matrix_row){
        16u, 16u, 16u, 1, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_F32, RDNA4DC_MATRIX_F32, 0
    };

    assert(gm_mlx_wmma_device_caps_ok(&mcaps, GM_MLX_WMMA_DTYPE_FP16,
                                      true, true, 32u, 64u, true, false, true, 1024u) == true);
    assert(gm_mlx_wmma_device_caps_ok(&mcaps, GM_MLX_WMMA_DTYPE_BF16,
                                      true, true, 32u, 64u, true, false, true, 1024u) == false);
    assert(gm_mlx_wmma_device_caps_ok(&mcaps, GM_MLX_WMMA_DTYPE_BF16,
                                      true, true, 32u, 64u, true, true, true, 1024u) == true);
    /* Missing 16-bit SSBO or subgroup size control must fail closed. */
    assert(gm_mlx_wmma_device_caps_ok(&mcaps, GM_MLX_WMMA_DTYPE_FP16,
                                      true, true, 32u, 64u, true, true, false, 1024u) == false);
    assert(gm_mlx_wmma_device_caps_ok(&mcaps, GM_MLX_WMMA_DTYPE_FP16,
                                      false, true, 32u, 64u, true, true, true, 1024u) == false);
    assert(gm_mlx_wmma_device_caps_ok(&mcaps, GM_MLX_WMMA_DTYPE_FP16,
                                      true, true, 64u, 64u, true, true, true, 1024u) == false);
    assert(gm_mlx_wmma_device_caps_ok(&mcaps, GM_MLX_WMMA_DTYPE_FP16,
                                      true, true, 32u, 64u, true, true, true, 64u) == false);
}

static void test_classify_kernel(void) {
    const uint32_t kCleanMask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    rdna4x_v4_bind_plan_t clean = make_mlx_plan(kCleanMask);
    gm_mlx_wmma_kernel_info_t info;

    /* All 4 transpose pairs x 2 dtypes must match cleanly. */
    const char *modes[4] = { "nn", "nt", "tn", "tt" };
    for (int i = 0; i < 4; ++i) {
        char name[128];
        snprintf(name, sizeof(name),
                 "steel_gemm_fused_%s_float16_float16_bm64_bn64_bk16_wm2_wn2", modes[i]);
        assert(gm_mlx_wmma_classify_kernel(name, &clean, NULL, &info) == true);
        assert(info.eligible == 1u);
        assert(info.dtype == GM_MLX_WMMA_DTYPE_FP16);
        assert(info.trans_a == ((i >= 2) ? 1u : 0u));
        assert(info.trans_b == ((i & 1) ? 1u : 0u));
        assert(info.bm == 64u && info.bn == 64u && info.bk == 16u && info.wm == 2u && info.wn == 2u);

        snprintf(name, sizeof(name),
                 "steel_gemm_fused_%s_bfloat16_bfloat16_bm64_bn32_bk32_wm2_wn2", modes[i]);
        assert(gm_mlx_wmma_classify_kernel(name, &clean, NULL, &info) == true);
        assert(info.eligible == 1u);
        assert(info.dtype == GM_MLX_WMMA_DTYPE_BF16);
        assert(info.bm == 64u && info.bn == 32u && info.bk == 32u);
    }

    /* Reject FP32, mixed precision, quantized qmm, nax, and trailing suffixes. */
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float32_float32_bm64_bn64_bk16_wm2_wn2", &clean, NULL, &info) == false);
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float32_bm64_bn64_bk16_wm2_wn2", &clean, NULL, &info) == false);
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nax_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &clean, NULL, &info) == false);
    assert(gm_mlx_wmma_classify_kernel(
        "affine_qmm_t_float16_gs64_b4_bm64_bn64_bk32", &clean, NULL, &info) == false);
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2_extra", &clean, NULL, &info) == false);

    /* Reject fused epilogue (C/addmm slots 2 or 5) and broadcast batch (slots 6 or 7). */
    rdna4x_v4_bind_plan_t with_epilogue = make_mlx_plan(kCleanMask | (1u << 2u) | (1u << 5u));
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &with_epilogue, NULL, &info) == false);
    rdna4x_v4_bind_plan_t with_batch = make_mlx_plan(kCleanMask | (1u << 6u) | (1u << 7u));
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &with_batch, NULL, &info) == false);

    /* Reject explicit function constants for use_out_source, do_axpby, or has_batch. */
    gm_mlx_wmma_fc_flags_t fc = { .has_explicit_fcs = true, .use_out_source = true };
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &clean, &fc, &info) == false);
    fc = (gm_mlx_wmma_fc_flags_t){ .has_explicit_fcs = true, .do_axpby = true };
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &clean, &fc, &info) == false);
    fc = (gm_mlx_wmma_fc_flags_t){ .has_explicit_fcs = true, .has_batch = true };
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &clean, &fc, &info) == false);
    fc = (gm_mlx_wmma_fc_flags_t){ .has_explicit_fcs = true };
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &clean, &fc, &info) == true);

    /* Accept MLX 0.32+ explicit suffix with pure dense flags and any align_{M,N,K} combo. */
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2_has_batch_n_use_out_source_n_do_axpby_n_align_M_t_align_N_t_align_K_t",
        &clean, NULL, &info) == true);
    assert(info.eligible == 1u && info.dtype == GM_MLX_WMMA_DTYPE_FP16);
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nt_bfloat16_bfloat16_bm64_bn64_bk16_wm2_wn2_has_batch_n_use_out_source_n_do_axpby_n_align_M_n_align_N_t_align_K_n",
        &clean, NULL, &info) == true);
    assert(info.eligible == 1u && info.dtype == GM_MLX_WMMA_DTYPE_BF16 && info.trans_b == 1u);

    /* Reject MLX 0.32+ suffix when has_batch, use_out_source, or do_axpby is true. */
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2_has_batch_t_use_out_source_n_do_axpby_n_align_M_t_align_N_t_align_K_t",
        &clean, NULL, &info) == false);
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2_has_batch_n_use_out_source_t_do_axpby_n_align_M_t_align_N_t_align_K_t",
        &clean, NULL, &info) == false);
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2_has_batch_n_use_out_source_n_do_axpby_t_align_M_t_align_N_t_align_K_t",
        &clean, NULL, &info) == false);

    /* Accept BDA push-constant buffer bindings: set0={4} + push={0,1,3} (including
     * needs_zero_address + RDNA4X_V4_PF_ZERO_ADDRESS null-guard emitted by m2vrt),
     * and set0={} + push={0,1,3,4}. */
    rdna4x_v4_bind_plan_t bda_mix = make_mlx_plan(1u << 4u);
    bda_mix.needs_zero_address = 1u;
    bda_mix.stages[0].npush = 4u;
    bda_mix.stages[0].push[0] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 0u };
    bda_mix.stages[0].push[1] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 1u };
    bda_mix.stages[0].push[2] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 3u };
    bda_mix.stages[0].push[3] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_ZERO_ADDRESS, .slot_stage = 0u, .slot_index = 0u };
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2_has_batch_n_use_out_source_n_do_axpby_n_align_M_t_align_N_t_align_K_t",
        &bda_mix, NULL, &info) == true);

    rdna4x_v4_bind_plan_t bda_all = make_mlx_plan(0u);
    bda_all.stages[0].npush = 4u;
    bda_all.stages[0].push[0] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 0u };
    bda_all.stages[0].push[1] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 1u };
    bda_all.stages[0].push[2] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 3u };
    bda_all.stages[0].push[3] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 4u };
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_bfloat16_bfloat16_bm64_bn64_bk16_wm2_wn2", &bda_all, NULL, &info) == true);

    /* Reject extra BDA slot 2 (epilogue C buffer) in push constants. */
    bda_mix.stages[0].npush = 4u;
    bda_mix.stages[0].push[3] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_stage = RDNA4X_V4_STAGE_KERNEL, .slot_index = 2u };
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &bda_mix, NULL, &info) == false);

    /* Reject bindless heap. */
    rdna4x_v4_bind_plan_t bindless = clean;
    bindless.uses_bindless_heap = 1u;
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &bindless, NULL, &info) == false);
}

static void test_prepare_dispatch(void) {
    const uint32_t kCleanMask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    rdna4x_v4_bind_plan_t clean = make_mlx_plan(kCleanMask);
    gm_mlx_wmma_kernel_info_t info;
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16_wm2_wn2", &clean, NULL, &info));

    /* 1. Aligned 2048^3 GEMM. */
    gm_mlx_gemm_params_t gp = make_params(2048, 2048, 2048, 2048, 2048, 2048, 64, 64, 16, 0, 0, 0, 0, 0);
    gm_mlx_wmma_dispatch_in_t in = {
        .params_ptr = (const uint8_t *)&gp,
        .params_len = sizeof(gp),
        .orig_grid_x = 32u,
        .orig_grid_y = 32u,
        .orig_grid_z = 1u,
        .a_off = 0ull, .a_len = 2048ull * 2048ull * 2ull,
        .b_off = 0ull, .b_len = 2048ull * 2048ull * 2ull,
        .d_off = 0ull, .d_len = 2048ull * 2048ull * 2ull,
        .a_id = 0x100u, .b_id = 0x200u, .d_id = 0x300u,
        .min_ssbo_align = 16u,
        .d_read_only = false,
    };
    gm_mlx_wmma_dispatch_out_t out;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == true);
    assert(out.grid_x == 32u && out.grid_y == 32u && out.grid_z == 1u);
    assert(out.spec_trans_a == 0u && out.spec_trans_b == 0u && out.spec_aligned == 1u);
    assert(out.pc.m == 2048u && out.pc.n == 2048u && out.pc.k == 2048u);

    /* 2. Unaligned 137x211x53 with swizzle_log=1 and non-aligned SSBO offset residual. */
    gp = make_params(137, 211, 53, 64, 224, 224, 64, 64, 16, 1, 0, 0, 0, 0);
    in.params_ptr = (const uint8_t *)&gp;
    in.orig_grid_x = (uint32_t)gp.tiles_n * 2u; /* 4 * 2 = 8 */
    in.orig_grid_y = ((uint32_t)gp.tiles_m + 1u) / 2u; /* ceil(3/2) = 2 */
    in.orig_grid_z = 1u;
    in.a_off = 34ull; in.a_len = 34ull + (136ull * 64ull + 53ull) * 2ull;
    in.b_off = 18ull; in.b_len = 18ull + (52ull * 224ull + 211ull) * 2ull;
    in.d_off = 66ull; in.d_len = 66ull + (136ull * 224ull + 211ull) * 2ull;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == true);
    assert(out.spec_aligned == 0u);
    assert(out.grid_x == 4u && out.grid_y == 3u && out.grid_z == 1u);
    assert(out.a_desc_off == 32ull && out.pc.a_base_el == 1u);
    assert(out.b_desc_off == 16ull && out.pc.b_base_el == 1u);
    assert(out.d_desc_off == 64ull && out.pc.d_base_el == 1u);

    /* 3. Buffer too short by 2 bytes must fail closed. */
    in.d_len -= 2ull;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == false);
    in.d_len += 2ull;

    /* 4. 3D batched GEMM (batch = 4, batch_ndim = 1). */
    const int64_t bsa = 128 * 96, bsb = 96 * 256, bsd = 128 * 256;
    gp = make_params(128, 256, 96, 96, 256, 256, 64, 64, 16, 0, 1, bsa, bsb, bsd);
    in.orig_grid_x = 4u; in.orig_grid_y = 2u; in.orig_grid_z = 4u;
    in.a_off = 0ull; in.a_len = (uint64_t)(4 * bsa) * 2ull;
    in.b_off = 0ull; in.b_len = (uint64_t)(4 * bsb) * 2ull;
    in.d_off = 0ull; in.d_len = (uint64_t)(4 * bsd) * 2ull;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == true);
    assert(out.grid_x == 4u && out.grid_y == 2u && out.grid_z == 4u && out.spec_aligned == 1u);
    assert(out.pc.batch_stride_a == (uint32_t)bsa);
    assert(out.pc.batch_stride_b == (uint32_t)bsb);
    assert(out.pc.batch_stride_d == (uint32_t)bsd);

    /* Reject overlapping batch output stride. */
    gp.batch_stride_d = bsd - 1;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == false);
    gp.batch_stride_d = bsd;

    /* Reject aliasing D==A, D==B, read-only D, odd byte offset, short params, batch_ndim>1. */
    in.d_id = in.a_id;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == false);
    in.d_id = 0x300u;

    in.d_read_only = true;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == false);
    in.d_read_only = false;

    in.a_off = 3ull;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == false);
    in.a_off = 0ull;

    in.params_len = 64u;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == false);
    in.params_len = sizeof(gp);

    gp.batch_ndim = 2;
    assert(gm_mlx_wmma_prepare_dispatch(&info, &in, &out) == false);
    gp.batch_ndim = 1;

    /* Reject NT/TN/TT with insufficient leading dimension, accept valid NT/TN/TT. */
    gm_mlx_wmma_kernel_info_t info_tt;
    assert(gm_mlx_wmma_classify_kernel(
        "steel_gemm_fused_tt_bfloat16_bfloat16_bm64_bn64_bk16_wm2_wn2", &clean, NULL, &info_tt));
    gp = make_params(128, 256, 96, 128, 96, 256, 64, 64, 16, 0, 0, 0, 0, 0);
    in.orig_grid_x = 4u; in.orig_grid_y = 2u; in.orig_grid_z = 1u;
    in.a_len = 96ull * 128ull * 2ull;
    in.b_len = 256ull * 96ull * 2ull;
    in.d_len = 128ull * 256ull * 2ull;
    assert(gm_mlx_wmma_prepare_dispatch(&info_tt, &in, &out) == true);
    assert(out.spec_trans_a == 1u && out.spec_trans_b == 1u && out.spec_aligned == 1u);
    gp.lda = 127; /* < M for trans_a=1 */
    assert(gm_mlx_wmma_prepare_dispatch(&info_tt, &in, &out) == false);
}

static void test_embedded_spv_headers(void) {
    assert(sizeof(garnet_mlx_gemm_wmma_f16_spv) >= 20u);
    assert(sizeof(garnet_mlx_gemm_wmma_bf16_spv) >= 20u);
    assert(garnet_mlx_gemm_wmma_f16_spv[0] == 0x07230203u);
    assert(garnet_mlx_gemm_wmma_bf16_spv[0] == 0x07230203u);
}

int main(void) {
    test_policy_and_caps();
    test_classify_kernel();
    test_prepare_dispatch();
    test_embedded_spv_headers();
    printf("PASS: test-core-mlx-wmma\n");
    return 0;
}
