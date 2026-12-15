/*
 * test-core-pipeline-wmma.c - Linux ASan+UBSan behavioral test suite for
 * gm_pipeline_core: 256-entry Render PSO LRU + kill-switch, multi-threaded
 * C11 compute specialization open-addressing hash table, labeled compute PSO
 * cache admission, GPL & GRBA archive merge, graphics-only opt-in async PSO,
 * WindowServer pre-warm planner, and CoreML/MPS/MPSGraph WMMA dispatch hook
 * (FP16/BF16/INT8 default ON, FP32 exact/bf16split/fp16, batch>1 fail-closed).
 */
#include "mock_vk_device.h"
#include "core/gm_pipeline_core.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    gm_comp_spec_table_t *tbl;
    uint32_t              tid;
} spec_thread_arg_t;

static void *spec_worker(void *arg) {
    spec_thread_arg_t *a = (spec_thread_arg_t *)arg;
    for (uint32_t i = 0u; i < 64u; ++i) {
        gm_comp_spec_key_t k = {
            .local = { 8u + (a->tid % 4u), 8u + (i % 8u), 1u },
            .multi_region_flags = i & 3u,
        };
        VkPipeline p = (VkPipeline)(uintptr_t)(0x50000u + a->tid * 1000u + i);
        gm_comp_spec_insert(a->tbl, &k, p);
        VkPipeline got = gm_comp_spec_lookup(a->tbl, &k);
        assert(got != VK_NULL_HANDLE);
    }
    return NULL;
}

static void test_comp_spec_multithreaded_hash_table(void) {
    gm_comp_spec_table_t tbl;
    gm_comp_spec_init(&tbl, 8u);

    pthread_t th[8];
    spec_thread_arg_t args[8];
    for (uint32_t t = 0u; t < 8u; ++t) {
        args[t].tbl = &tbl;
        args[t].tid = t;
        assert(pthread_create(&th[t], NULL, spec_worker, &args[t]) == 0);
    }
    for (uint32_t t = 0u; t < 8u; ++t) pthread_join(th[t], NULL);
    assert(tbl.count > 0u);
    assert(tbl.cap >= 16u);

    gm_comp_spec_destroy(&tbl, NULL);
}

static void test_render_pso_lru_and_kill_switch(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_pipeline_mgr_t mgr;
    gm_pipeline_mgr_init(&mgr, &vkd, 8);
    assert(mgr.render_pso_cache_on);

    /* Fill past 256-entry capacity and verify LRU eviction returns evicted value pointer. */
    uint32_t evicted_count = 0u;
    for (uint32_t i = 1u; i <= 270u; ++i) {
        garnet_render_pso_key_t k;
        garnet_render_pso_key_init(&k, 1ull);
        snprintf(k.vsha, sizeof(k.vsha), "vs-%06u", i);
        snprintf(k.fsha, sizeof(k.fsha), "fs-%06u", i * 3u);
        k.sample_count = 1u;
        garnet_render_pso_key_finalize(&k);
        void *ev = gm_render_pso_cache_insert(&mgr, &k, (void *)(uintptr_t)i);
        if (ev) evicted_count++;
    }
    assert(evicted_count >= 14u);

    /* Lookup hit & miss telemetry. */
    garnet_render_pso_key_t k_hit;
    garnet_render_pso_key_init(&k_hit, 1ull);
    snprintf(k_hit.vsha, sizeof(k_hit.vsha), "vs-%06u", 270u);
    snprintf(k_hit.fsha, sizeof(k_hit.fsha), "fs-%06u", 270u * 3u);
    k_hit.sample_count = 1u;
    garnet_render_pso_key_finalize(&k_hit);
    assert(gm_render_pso_cache_lookup(&mgr, &k_hit) == (void *)(uintptr_t)270u);
    assert(mgr.render_pso_hits == 1u);

    garnet_render_pso_key_t k_miss;
    garnet_render_pso_key_init(&k_miss, 1ull);
    snprintf(k_miss.vsha, sizeof(k_miss.vsha), "vs-%06u", 1u);
    snprintf(k_miss.fsha, sizeof(k_miss.fsha), "fs-%06u", 3u);
    k_miss.sample_count = 1u;
    garnet_render_pso_key_finalize(&k_miss);
    assert(gm_render_pso_cache_lookup(&mgr, &k_miss) == NULL);
    assert(mgr.render_pso_misses == 1u);

    /* Render PSO LRU admission excludes render fallback, tessellation, ICB, VFT, and RT. */
    assert(gm_render_pso_cache_admit(&mgr, false, false, false, false, false));
    assert(!gm_render_pso_cache_admit(&mgr, true, false, false, false, false));
    assert(!gm_render_pso_cache_admit(&mgr, false, true, false, false, false));
    assert(!gm_render_pso_cache_admit(&mgr, false, false, true, false, false));
    assert(!gm_render_pso_cache_admit(&mgr, false, false, false, true, false));
    assert(!gm_render_pso_cache_admit(&mgr, false, false, false, false, true));

    /* Labeled compute PSO admission excludes reflection/ICB/VFT/RT. */
    assert(gm_comp_pso_cache_admit(&mgr, false, false, false, false));
    assert(!gm_comp_pso_cache_admit(&mgr, true, false, false, false));
    assert(!gm_comp_pso_cache_admit(&mgr, false, true, false, false));
    assert(!gm_comp_pso_cache_admit(&mgr, false, false, true, false));
    assert(!gm_comp_pso_cache_admit(&mgr, false, false, false, true));

    gm_pipeline_mgr_destroy(&mgr);

    /* Verify GARNET_NO_RENDER_PSO_CACHE=1 disables the render PSO LRU. */
    mock_vk_set_env(&mock, "GARNET_NO_RENDER_PSO_CACHE", "1");
    gm_pipeline_mgr_init(&mgr, &vkd, 8);
    assert(!mgr.render_pso_cache_on);
    assert(gm_render_pso_cache_insert(&mgr, &k_hit, (void *)0x1234) == NULL);
    assert(gm_render_pso_cache_lookup(&mgr, &k_hit) == NULL);

    gm_pipeline_mgr_destroy(&mgr);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_graphics_only_async_pso_and_grba_merge(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_set_env(&mock, "GARNET_APP_ASYNC_PSO", "1");
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_pipeline_mgr_t mgr;
    gm_pipeline_mgr_init(&mgr, &vkd, 8);
    assert(mgr.app_async_pso_on);

    /* Inject VK_PIPELINE_COMPILE_REQUIRED -> installs placeholder atomically, requests bg compile. */
    mock.inject_compile_required = true;
    VkGraphicsPipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gm_render_pso_fast_t pso;
    bool needs_bg = false;
    VkPipeline placeholder = (VkPipeline)(uintptr_t)0x9001u;
    assert(gm_render_pso_try_fast_or_placeholder(&mgr, &ci, placeholder, &pso, &needs_bg) == VK_PIPELINE_COMPILE_REQUIRED);
    assert(needs_bg);
    assert(pso.async_pending);
    assert((VkPipeline)atomic_load(&pso.vk_pipeline) == placeholder);
    assert(mgr.async_placeholders_installed == 1u);

    /* Publish real pipeline atomically. */
    VkPipeline real_p = (VkPipeline)(uintptr_t)0x9002u;
    gm_render_pso_publish_async(&pso, real_p);
    assert(!pso.async_pending);
    assert((VkPipeline)atomic_load(&pso.vk_pipeline) == real_p);

    /* Fast cache hit when compile not required. */
    mock.inject_compile_required = false;
    assert(gm_render_pso_try_fast_or_placeholder(&mgr, &ci, placeholder, &pso, &needs_bg) == VK_SUCCESS);
    assert(!needs_bg);
    assert(mgr.async_fast_hits == 1u);
    VkPipeline created = (VkPipeline)atomic_load(&pso.vk_pipeline);
    vk.destroy_pipeline(vkd.dev, created, NULL);

    /* GRBA archive merge: rejects invalid magic, merges valid "GRBA" blob. */
    uint8_t bad_blob[16] = { 'B', 'A', 'D', '!' };
    assert(gm_pipeline_merge_grba_cache(&mgr, bad_blob, sizeof(bad_blob)) == VK_ERROR_FORMAT_NOT_SUPPORTED);

    uint8_t grba[24];
    memset(grba, 0, sizeof(grba));
    memcpy(grba, "GRBA", 4u);
    uint32_t ver = 1u;
    uint32_t payload_len = 8u;
    memcpy(grba + 4u, &ver, 4u);
    memcpy(grba + 8u, &payload_len, 4u);
    assert(gm_pipeline_merge_grba_cache(&mgr, grba, sizeof(grba)) == VK_SUCCESS);
    assert(mgr.grba_merges == 1u);
    assert(mock.merge_cache_calls == 1u);

    /* WindowServer pre-warm planner emits 8 variants when WS is enabled. */
    gm_pipeline_mgr_destroy(&mgr);
    gm_vk_device_close(&vkd);

    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_pipeline_mgr_init(&mgr, &vkd, 8);
    assert(!mgr.app_async_pso_on); /* WS never uses app async PSO */
    assert(mgr.prewarm_enabled);
    uint32_t cfmts[16], dfmts[16];
    uint32_t nvar = gm_pipeline_ws_prewarm_variants(&mgr, cfmts, dfmts, 16u);
    assert(nvar == 6u);

    gm_pipeline_mgr_destroy(&mgr);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_coreml_mps_wmma_hook_and_batch_guard(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_pipeline_mgr_t mgr;
    gm_pipeline_mgr_init(&mgr, &vkd, 8);
    assert(mgr.wmma_policy.enabled);
    assert(mgr.wmma_policy.fp32_mode == GM_FP32_MODE_EXACT);

    /* Classify FP16 / F1632 / BF16 / INT8 / FP32 GEMM and FP16 NHWC/NCHW Conv2D. */
    gm_wmma_kernel_meta_t km;
    assert(gm_wmma_classify_kernel("f16MatrixMultiplyNN", NULL, NULL, 0u, &km));
    assert(km.op_kind == GM_WMMA_OP_GEMM_FP16 && !km.trans_a && !km.trans_b);

    assert(gm_wmma_classify_kernel("f1632MatrixMultiplyTN_aligned", NULL, NULL, 0u, &km));
    assert(km.op_kind == GM_WMMA_OP_GEMM_F1632 && km.trans_a && !km.trans_b && km.aligned);

    assert(gm_wmma_classify_kernel("bf16MatrixMultiplyNT", NULL, NULL, 0u, &km));
    assert(km.op_kind == GM_WMMA_OP_GEMM_BF16 && !km.trans_a && km.trans_b);

    assert(gm_wmma_classify_kernel("i8MatrixMultiplyTT", NULL, NULL, 0u, &km));
    assert(km.op_kind == GM_WMMA_OP_GEMM_INT8 && km.trans_a && km.trans_b);

    assert(gm_wmma_classify_kernel("fp8e4m3MatrixMultiplyNT", NULL, NULL, 0u, &km));
    assert(km.op_kind == GM_WMMA_OP_GEMM_FP8_E4M3 && !km.trans_a && km.trans_b && gm_wmma_op_is_gemm(km.op_kind));

    assert(gm_wmma_classify_kernel("fp8e5m2MatrixMultiplyTN_aligned", NULL, NULL, 0u, &km));
    assert(km.op_kind == GM_WMMA_OP_GEMM_FP8_E5M2 && km.trans_a && !km.trans_b && km.aligned && gm_wmma_op_is_gemm(km.op_kind));

    assert(gm_wmma_classify_kernel("ndArrayConvolution2DAMD_NCHW_half", NULL, NULL, 0u, &km));
    assert(km.op_kind == GM_WMMA_OP_CONV_NCHW_FP16 && !gm_wmma_op_is_gemm(km.op_kind));

    assert(gm_wmma_classify_kernel("AMDConvolution::ndArrayConvolution2DAMD_NCHW", NULL, NULL, 0u, &km));
    assert(km.op_kind == GM_WMMA_OP_CONV_NCHW_FP32 && !gm_wmma_op_is_gemm(km.op_kind));

    /* Dispatch hook fires for FP16 GEMM (default ON -> Tier::BDirect). */
    gm_compute_pso_fast_t pso;
    memset(&pso, 0, sizeof(pso));
    assert(gm_wmma_classify_kernel("f16MatrixMultiplyNN", NULL, NULL, 0u, &pso.wmma));

    gm_mps_gemm_params_t params = {
        .result_rows = 256u, .result_cols = 256u, .inner_dim = 256u,
        .lda_bytes = 512u, .ldb_bytes = 512u, .ldc_bytes = 512u, .ldd_bytes = 512u,
        .alpha = 1.0f, .beta = 0.0f,
    };
    gm_wmma_dispatch_req_t req = {
        .bufs = { (VkBuffer)1, (VkBuffer)2, (VkBuffer)3, (VkBuffer)4, (VkBuffer)5 },
        .lengths = { 262144u, 262144u, 262144u, 262144u, sizeof(params) },
        .ids = { 1u, 2u, 3u, 4u, 5u },
        .params_ptr = &params,
        .params_len = sizeof(params),
        .grid = { 8u, 8u, 1u },
        .batch = 1u,
    };
    gm_wmma_dispatch_plan_t plan;
    assert(gm_wmma_dispatch_hook(&mgr, &pso, &req, (VkCommandBuffer)1,
                                 (VkPipeline)0x7001, (VkPipelineLayout)0x7002, &plan));
    assert(plan.use_bdirect);
    assert(plan.grid_x == 2u && plan.grid_y == 2u && plan.grid_z == 1u);
    assert(mock.push_desc_calls == 1u && mock.dispatch_calls == 1u);
    assert(mgr.wmma_dispatches == 1u);

    /* Batch > 1 with zero batch strides MUST fail closed (preventing silent b>=1 corruption). */
    req.batch = 4u;
    req.batch_stride_a = 0u;
    assert(!gm_wmma_dispatch_hook(&mgr, &pso, &req, (VkCommandBuffer)1,
                                  (VkPipeline)0x7001, (VkPipelineLayout)0x7002, &plan));
    assert(mgr.wmma_fallbacks == 1u);

    /* Batch > 1 WITH valid non-zero strides succeeds with grid_z = batch. */
    req.batch_stride_a = 65536u;
    req.batch_stride_b = 65536u;
    req.batch_stride_d = 65536u;
    assert(gm_wmma_dispatch_hook(&mgr, &pso, &req, (VkCommandBuffer)1,
                                 (VkPipeline)0x7001, (VkPipelineLayout)0x7002, &plan));
    assert(plan.grid_z == 4u);

    /* Verify garnet_mps_wmma.h direct batch > 1 fail-closed guard on 2D-tile dispatch. */
    uint8_t buf26[176];
    memset(buf26, 0, sizeof(buf26));
    uint32_t u32;
    u32 = 64u; memcpy(buf26 + 0u, &u32, 4u);   /* ic */
    u32 = 64u; memcpy(buf26 + 4u, &u32, 4u);   /* oc */
    u32 = 64u; memcpy(buf26 + 8u, &u32, 4u);   /* src_stride_x */
    u32 = 64u; memcpy(buf26 + 12u, &u32, 4u);  /* dst_stride_x */
    u32 = 64u; memcpy(buf26 + 16u, &u32, 4u);  /* wt_stride_ic */
    u32 = 32u; memcpy(buf26 + 32u, &u32, 4u);  /* out_w */
    u32 = 32u; memcpy(buf26 + 36u, &u32, 4u);  /* out_h */
    u32 = 4u;  memcpy(buf26 + 144u, &u32, 4u); /* tiles_0 */
    u32 = 2u;  memcpy(buf26 + 160u, &u32, 4u); /* tiles_1 == 2 (batch > 1!) */

    garnet_mps_wmma_kernel_info_t ck;
    memset(&ck, 0, sizeof(ck));
    ck.eligible = 1u;
    ck.conv_kind = GARNET_MPS_CONV_1X1;
    ck.uses_2d_tiles = 1u;
    ck.src_slot = 29; ck.wt_slot = 28; ck.out_slot = 27; ck.bias_slot = -1; ck.res_slot = -1;

    garnet_mps_wmma_dispatch_in_t conv_in;
    memset(&conv_in, 0, sizeof(conv_in));
    conv_in.buf26 = buf26;
    conv_in.buf26_len = sizeof(buf26);
    conv_in.orig_grid_y = 2u;
    conv_in.orig_grid_z = 4u;
    conv_in.src_id = 1u; conv_in.wt_id = 2u; conv_in.out_id = 3u;
    conv_in.src_len = 1u << 20; conv_in.wt_len = 1u << 20; conv_in.out_len = 1u << 20;
    conv_in.min_ssbo_align = 16u;
    conv_in.allow_small = 1u;
    garnet_mps_wmma_dispatch_out_t conv_out;
    /* tiles_1 == 2 -> MUST fail closed (0)! */
    assert(garnet_mps_wmma_prepare_dispatch(&ck, GARNET_MPS_WMMA_FP32_SPLIT, &conv_in, &conv_out) == 0);
    /* tiles_1 == 1 and orig_grid_z > tiles_0 -> MUST also fail closed (0)! */
    u32 = 1u; memcpy(buf26 + 160u, &u32, 4u);
    conv_in.orig_grid_z = 8u;
    assert(garnet_mps_wmma_prepare_dispatch(&ck, GARNET_MPS_WMMA_FP32_SPLIT, &conv_in, &conv_out) == 0);
    /* tiles_1 == 1 and orig_grid_z == tiles_0 (batch == 1) -> succeeds! */
    conv_in.orig_grid_z = 4u;
    assert(garnet_mps_wmma_prepare_dispatch(&ck, GARNET_MPS_WMMA_FP32_SPLIT, &conv_in, &conv_out) == 1);

    /* FP32 GEMM: exact tiled SGEMM default (use_bdirect=false), bf16split/fp16 opt-in enables BDirect WMMA. */
    assert(gm_wmma_classify_kernel("f32MatrixMultiplyNN", NULL, NULL, 0u, &pso.wmma));
    params.lda_bytes = 1024u; params.ldb_bytes = 1024u;
    params.ldc_bytes = 1024u; params.ldd_bytes = 1024u;
    req.batch = 1u;
    assert(gm_wmma_plan_dispatch(&mgr, &pso.wmma, &req, &plan));
    assert(!plan.use_bdirect && plan.fp32_mode == GM_FP32_MODE_EXACT);

    mgr.wmma_policy = gm_wmma_parse_policy(false, "1", "bf16split");
    assert(mgr.wmma_policy.fp32_mode == GM_FP32_MODE_BF16SPLIT);
    assert(gm_wmma_plan_dispatch(&mgr, &pso.wmma, &req, &plan));
    assert(plan.use_bdirect && plan.fp32_mode == GM_FP32_MODE_BF16SPLIT);

    /* GARNET_MPS_WMMA=0 kill-switch & WindowServer exclusion (must also kill conv_fp32_mode). */
    gm_wmma_policy_t kill_pol = gm_wmma_parse_policy(false, "0", "fp16");
    assert(!kill_pol.enabled && kill_pol.conv_fp32_mode == GARNET_MPS_WMMA_OFF);
    gm_wmma_policy_t kill_split = gm_wmma_parse_policy(false, "off", "bf16split");
    assert(!kill_split.enabled && kill_split.conv_fp32_mode == GARNET_MPS_WMMA_OFF);
    gm_wmma_policy_t ws_pol = gm_wmma_parse_policy(true, "1", "fp16");
    assert(!ws_pol.enabled && ws_pol.is_ws && ws_pol.conv_fp32_mode == GARNET_MPS_WMMA_OFF);

    /* Fail-closed guards: missing dedicated WMMA pipeline, missing coop-matrix cap, read-only D. */
    assert(gm_wmma_classify_kernel("f16MatrixMultiplyNN", NULL, NULL, 0u, &pso.wmma));
    params.lda_bytes = 512u; params.ldb_bytes = 512u; params.ldc_bytes = 512u; params.ldd_bytes = 512u;
    req.batch = 1u;
    assert(!gm_wmma_dispatch_hook(&mgr, &pso, &req, (VkCommandBuffer)1,
                                  VK_NULL_HANDLE, (VkPipelineLayout)0x7002, &plan));
    req.d_read_only = true;
    assert(!gm_wmma_dispatch_hook(&mgr, &pso, &req, (VkCommandBuffer)1,
                                  (VkPipeline)0x7001, (VkPipelineLayout)0x7002, &plan));
    req.d_read_only = false;
    vkd.feats.cooperative_matrix = false;
    assert(!gm_wmma_plan_dispatch(&mgr, &pso.wmma, &req, &plan));
    vkd.feats.cooperative_matrix = true;

    /* Classifier: FP16 NHWC Conv2D detected via SPIR-V Float16, non-WMMA rejected cleanly. */
    const uint32_t spv_f16[] = {
        0x07230203u, 0x00010500u, 0u, 16u, 0u,
        (3u << 16u) | 22u, 1u, 16u, /* OpTypeFloat %1 16 */
    };
    assert(gm_wmma_classify_kernel(GARNET_MPS_WMMA_KERNEL_NAME, NULL, spv_f16,
                                   sizeof(spv_f16) / sizeof(spv_f16[0]), &km));
    assert(km.eligible && km.op_kind == GM_WMMA_OP_CONV_NHWC_FP16);
    assert(!gm_wmma_classify_kernel("arbitrary_user_compute_kernel", NULL, NULL, 0u, &km));
    assert(!km.eligible && km.op_kind == GM_WMMA_OP_NONE);

    gm_pipeline_mgr_destroy(&mgr);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static int g_retain_cb_calls = 0;
static void test_rpso_retain_cb(void *p) {
    if (p) g_retain_cb_calls++;
}

static void test_v021_comp_spec_dup_and_rpso_retained_lookup(void) {
    /* 1. gm_comp_spec_insert_or_get returns existing pipeline on duplicate key. */
    gm_comp_spec_table_t tbl;
    gm_comp_spec_init(&tbl, 8u);
    gm_comp_spec_key_t k = { .local = { 16u, 16u, 1u } };
    bool inserted = false;
    VkPipeline p1 = (VkPipeline)(uintptr_t)0xA001u;
    VkPipeline p2 = (VkPipeline)(uintptr_t)0xA002u;
    assert(gm_comp_spec_insert_or_get(&tbl, &k, p1, &inserted) == p1 && inserted);
    assert(gm_comp_spec_insert_or_get(&tbl, &k, p2, &inserted) == p1 && !inserted);
    gm_comp_spec_destroy(&tbl, NULL);

    /* 2. gm_render_pso_cache_lookup_retained invokes retain callback under lock. */
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);
    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_pipeline_mgr_t mgr;
    gm_pipeline_mgr_init(&mgr, &vkd, 8);
    garnet_render_pso_key_t rk;
    garnet_render_pso_key_init(&rk, 1ull);
    snprintf(rk.vsha, sizeof(rk.vsha), "vs-retained");
    snprintf(rk.fsha, sizeof(rk.fsha), "fs-retained");
    rk.sample_count = 1u;
    garnet_render_pso_key_finalize(&rk);
    void *sentinel = (void *)(uintptr_t)0xCAFEu;
    assert(gm_render_pso_cache_insert(&mgr, &rk, sentinel) == NULL);
    g_retain_cb_calls = 0;
    assert(gm_render_pso_cache_lookup_retained(&mgr, &rk, test_rpso_retain_cb) == sentinel);
    assert(g_retain_cb_calls == 1);

    gm_pipeline_mgr_destroy(&mgr);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

int main(void) {
    test_comp_spec_multithreaded_hash_table();
    test_render_pso_lru_and_kill_switch();
    test_graphics_only_async_pso_and_grba_merge();
    test_coreml_mps_wmma_hook_and_batch_guard();
    test_v021_comp_spec_dup_and_rpso_retained_lookup();
    printf("PASS test-core-pipeline-wmma\n");
    return 0;
}
