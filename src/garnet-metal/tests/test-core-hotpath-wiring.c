/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test-core-hotpath-wiring.c - Pure-C11 integration tests for unified hot-path
 * dispatch: modern RADV graphics (dynamic rendering, unified layouts, local read,
 * shader objects + EDS3, descriptor buffers, memoryless), native GFX12 compute PM4
 * (+ VK_KHR_pipeline_binary ingestion & dedicated compute queue enforcement),
 * native GFX12 WS2D PM4 (Compute-2D & KGQ + needs_radv_full_state_reemit handoff),
 * kill-switches, and GPU-serial retirement.
 */
#include "core/gm_hotpath_dispatch.h"
#include "mock_vk_device.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t submit_count;
    uint32_t last_hw_ip;
    uint32_t last_len_dw;
    uint64_t next_seq;
    bool     inject_fail;
} mock_pm4_transport_t;

static int mock_submit_ib(void *ctx, uint32_t hw_ip_type, uint32_t ctx_id,
                          const uint32_t *ib_dw, uint32_t len_dw, uint64_t *out_seq) {
    (void)ctx_id;
    mock_pm4_transport_t *tr = (mock_pm4_transport_t *)ctx;
    if (!tr || tr->inject_fail || !ib_dw || len_dw == 0u) return -1;
    tr->submit_count++;
    tr->last_hw_ip = hw_ip_type;
    tr->last_len_dw = len_dw;
    if (out_seq) *out_seq = ++tr->next_seq;
    return 0;
}

static int mock_wait_seq(void *ctx, uint32_t hw_ip_type, uint64_t seq, uint64_t timeout_ns) {
    (void)ctx; (void)hw_ip_type; (void)seq; (void)timeout_ns;
    return 0;
}

static void build_valid_vk_binary(uint8_t *out_buf, size_t *out_len,
                                  uint32_t stage, uint8_t user_sgprs) {
    static const uint32_t k_code[4] = {
        0xBF800000u, /* s_nop 0 */
        0xBF800000u, /* s_nop 0 */
        0xBFB00000u, /* GFX12 s_endpgm */
        0x00000000u,
    };
    gm_pm4_vk_binary_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = GM_PM4_VKBIN_MAGIC;
    hdr.version = GM_PM4_VKBIN_VERSION;
    hdr.meta.gc_version = GM_PM4_GC_12_0_0_NAVI44;
    hdr.meta.stage = stage;
    hdr.meta.rsrc1 = 0x00000040u;
    hdr.meta.rsrc2 = (uint32_t)user_sgprs << 1u;
    hdr.meta.rsrc3 = 0u;
    hdr.meta.sgpr_count = 16u;
    hdr.meta.vgpr_count = 16u;
    hdr.meta.user_sgpr_count = user_sgprs;
    hdr.meta.wave32 = 1u;
    hdr.meta.entry_offset = 0u;
    hdr.meta.code_size = (uint32_t)sizeof(k_code);
    gm_pm4_sha256(k_code, sizeof(k_code), hdr.code_sha256);

    memcpy(out_buf, &hdr, sizeof(hdr));
    memcpy(out_buf + sizeof(hdr), k_code, sizeof(k_code));
    *out_len = sizeof(hdr) + sizeof(k_code);
}

static void test_modern_radv_and_serial_retirement(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock.expose_lazy_mem_type = true;

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(gm_dr_is_enabled(&dev));
    assert(gm_dr_unified_layouts_enabled(&dev));
    assert(gm_dr_local_read_enabled(&dev));
    assert(gm_so_is_enabled(&dev));
    assert(gm_eds3_is_enabled(&dev));
    assert(gm_db_is_enabled(&dev));

    /* Memoryless attachment planning prefers lazy memory type when available. */
    gm_memoryless_req_t mreq = {
        .storage_mode = GM_MTL_STORAGE_MEMORYLESS,
        .requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                           VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
        .memory_type_bits = 0xFu,
        .sample_count = 4u,
        .is_depth_stencil = false,
        .allow_input_attachment = true,
    };
    gm_memoryless_plan_t mplan;
    assert(gm_memoryless_plan(&dev.mem_props, &mreq, &mplan));
    assert(mplan.valid && mplan.is_memoryless && mplan.uses_lazy_memory);
    assert((mplan.effective_usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0u);
    assert((mplan.effective_usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) != 0u);

    /* Disallowing input attachment rejects INPUT_ATTACHMENT_BIT (fail closed). */
    gm_memoryless_req_t no_in_mreq = mreq;
    no_in_mreq.allow_input_attachment = false;
    assert(!gm_memoryless_plan(&dev.mem_props, &no_in_mreq, &mplan));
    assert(!mplan.valid);

    /* Reject illegal storage usage on memoryless textures (fail closed). */
    gm_memoryless_req_t bad_mreq = mreq;
    bad_mreq.requested_usage = VK_IMAGE_USAGE_STORAGE_BIT;
    assert(!gm_memoryless_plan(&dev.mem_props, &bad_mreq, &mplan));
    assert(!mplan.valid);

    /* Dynamic rendering + local read + unified layout elision. */
    gm_dr_pass_desc_t pdesc;
    memset(&pdesc, 0, sizeof(pdesc));
    pdesc.render_area = (VkRect2D){ { 0, 0 }, { 1920u, 1080u } };
    pdesc.layer_count = 1u;
    pdesc.color_count = 1u;
    pdesc.color[0].view = (VkImageView)(uintptr_t)0x9001u;
    pdesc.color[0].format = VK_FORMAT_B8G8R8A8_UNORM;
    pdesc.color[0].sample_count = 1u;
    pdesc.color[0].load_action = GM_MTL_LOAD_CLEAR;
    pdesc.color[0].store_action = GM_MTL_STORE_STORE;
    gm_dr_built_pass_t built;
    assert(gm_dr_build_rendering_info(&dev, &pdesc, &built));
    assert(built.unified_layout_used);

    VkCommandBuffer fake_cmd = (VkCommandBuffer)(uintptr_t)0x5001u;
    assert(gm_dr_begin(&dev, fake_cmd, &built));
    gm_dr_local_read_map_t lrm;
    gm_dr_local_read_identity(&lrm, 1u);
    assert(gm_dr_cmd_apply_local_read(&dev, fake_cmd, &lrm));
    assert(gm_dr_end(&dev, fake_cmd));
    assert(mock.begin_rendering_calls == 1u && mock.end_rendering_calls == 1u);
    assert(mock.local_read_loc_calls == 1u && mock.local_read_inp_calls == 1u);
    assert(!gm_dr_requires_midpass_split(true, GM_LAYOUT_USE_COLOR_ATT, GM_LAYOUT_USE_SHADER_READ));

    /* Shader object manager + EDS3 + descriptor buffer manager + unified serial retirement. */
    gm_so_mgr_t so_mgr;
    gm_so_mgr_init(&so_mgr, &dev);
    gm_desc_buf_mgr_t db_mgr;
    assert(gm_db_mgr_init(&db_mgr, &dev, 65536u, 16384u) == VK_SUCCESS);
    assert(db_mgr.mode == GM_DB_MODE_DESCRIPTOR_BUFFER);

    gm_hotpath_router_t router;
    gm_hotpath_router_init(&router, &dev, &so_mgr, &db_mgr, NULL, 0u, NULL);

    static const uint32_t k_spv_vs[4] = { 0x07230203u, 0x00010500u, 1u, 10u };
    static const uint32_t k_spv_fs[4] = { 0x07230203u, 0x00010500u, 2u, 20u };
    gm_so_stage_desc_t vsd = {
        .stage = GM_SO_STAGE_VERTEX,
        .next_stage = VK_SHADER_STAGE_FRAGMENT_BIT,
        .spirv_words = k_spv_vs,
        .spirv_bytes = sizeof(k_spv_vs),
        .entry_point = "main",
        .layout_hash = 0x1111u,
    };
    gm_so_stage_desc_t fsd = vsd;
    fsd.stage = GM_SO_STAGE_FRAGMENT;
    fsd.next_stage = 0u;
    fsd.spirv_words = k_spv_fs;
    fsd.spirv_bytes = sizeof(k_spv_fs);

    VkShaderEXT linked[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    assert(gm_so_create_linked_pair(&so_mgr, &vsd, &fsd, linked) == VK_SUCCESS);
    assert(gm_so_cmd_bind_graphics(&dev, fake_cmd, linked[0], linked[1], VK_NULL_HANDLE, VK_NULL_HANDLE));
    assert(mock.bind_shaders_calls == 1u);

    gm_eds3_state_t eds3;
    gm_eds3_reset(&eds3);
    assert(gm_eds3_flush(&dev, fake_cmd, &eds3) == 8u);
    assert(gm_eds3_flush(&dev, fake_cmd, &eds3) == 0u);
    gm_eds3_set_polygon_mode(&eds3, VK_POLYGON_MODE_LINE);
    assert(gm_eds3_flush(&dev, fake_cmd, &eds3) == 1u);

    /* Frame 10: alloc descriptor slice + retire VS shader at serial 10. */
    gm_db_slice_t s10;
    assert(gm_db_alloc_resource_slice(&db_mgr, 256u, &s10));
    assert(gm_db_write_buffer_desc(&db_mgr, &s10, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   0x200000000ull, 4096u, VK_FORMAT_UNDEFINED));
    assert(gm_db_cmd_bind_rings(&db_mgr, fake_cmd));
    uint32_t bi = 0u;
    assert(gm_db_cmd_set_offsets(&db_mgr, fake_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 (VkPipelineLayout)(uintptr_t)0x7001u, 0u, 1u, &bi, &s10.offset));
    assert(gm_so_mgr_retire(&so_mgr, linked[0], 10ull));
    gm_hotpath_note_submit_serial(&router, 10ull);
    assert(so_mgr.current_serial == 10ull);

    /* Frame 20: alloc another slice + retire FS shader at serial 20. */
    gm_db_slice_t s20;
    assert(gm_db_alloc_resource_slice(&db_mgr, 256u, &s20));
    assert(gm_so_mgr_retire(&so_mgr, linked[1], 20ull));
    gm_hotpath_note_submit_serial(&router, 20ull);

    /* Complete serial 10 -> reaps ONLY linked[0] and reclaims ONLY frame 10 slice. */
    assert(gm_hotpath_reap_completed_serial(&router, 10ull) == 1u);
    assert(db_mgr.res_ring.in_use == s20.size);
    assert(so_mgr.retired_count == 1u);

    /* Complete serial 20 -> reaps linked[1] and reclaims remaining ring bytes. */
    assert(gm_hotpath_reap_completed_serial(&router, 20ull) == 1u);
    assert(db_mgr.res_ring.in_use == 0u);
    assert(so_mgr.retired_count == 0u);

    gm_hotpath_router_destroy(&router);
    gm_db_mgr_destroy(&db_mgr);
    gm_so_mgr_destroy(&so_mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_kill_switches_disable_modern_paths(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_set_env(&mock, "GARNET_DYNAMIC_RENDERING", "0");
    mock_vk_set_env(&mock, "GARNET_SHADER_OBJECT", "0");
    mock_vk_set_env(&mock, "GARNET_DESC_BUFFER", "0");

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!gm_dr_is_enabled(&dev));
    assert(!gm_dr_local_read_enabled(&dev));
    assert(!gm_so_is_enabled(&dev));
    assert(!gm_eds3_is_enabled(&dev));
    assert(!gm_db_is_enabled(&dev));

    gm_desc_buf_mgr_t db_mgr;
    assert(gm_db_mgr_init(&db_mgr, &dev, 65536u, 16384u) == VK_SUCCESS);
    assert(db_mgr.mode == GM_DB_MODE_LEGACY_FALLBACK);

    gm_hotpath_router_t router;
    gm_hotpath_router_init(&router, &dev, NULL, &db_mgr, NULL, 0u, NULL);
    assert(gm_hotpath_select_render_route(&router, false, NULL, NULL) == GM_ROUTE_LEGACY_RADV);
    assert(gm_hotpath_select_compute_route(&router, NULL, NULL) == GM_ROUTE_LEGACY_RADV);

    gm_hotpath_router_destroy(&router);
    gm_db_mgr_destroy(&db_mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_pm4_compute_and_pipeline_binary_ingestion(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);

    uint8_t vk_bin[256];
    size_t vk_bin_len = 0u;
    build_valid_vk_binary(vk_bin, &vk_bin_len, GM_PM4_STAGE_COMPUTE, 8u);
    mock.mock_pipeline_binary = vk_bin;
    mock.mock_pipeline_binary_len = vk_bin_len;

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.async_compute_on && dev.compute_qfi != dev.gfx_qfi);
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    assert(dev.feats.pipeline_binary);
#endif

    uint8_t code_heap[16384];
    gm_pm4_shader_cache_t cache;
    assert(gm_pm4_shader_cache_init(&cache, GM_PM4_GC_12_0_0_NAVI44,
                                    0x100000000ull, code_heap, sizeof(code_heap),
                                    32u, NULL) == GM_PM4_OK);

    mock_pm4_transport_t tr = { 0 };
    gm_hotpath_submit_ops_t sops = { &tr, mock_submit_ib, mock_wait_seq };

    /* Default OFF when GARNET_NATIVE_PM4 is unset. */
    gm_hotpath_router_t router;
    gm_hotpath_router_init(&router, &dev, NULL, NULL, &cache, 0u, &sops);
    assert(!router.pm4_compute_enabled);
    assert(router.dedicated_compute_queue_ok);
    gm_hotpath_router_destroy(&router);

    /* Explicit opt-in via GARNET_NATIVE_PM4=1 enables native compute PM4. */
    mock_vk_set_env(&mock, "GARNET_NATIVE_PM4", "1");
    gm_hotpath_router_init(&router, &dev, NULL, NULL, &cache, 0u, &sops);
    assert(router.pm4_compute_enabled);
    assert(router.dedicated_compute_queue_ok);

    /* Ingest compiled compute shader binary via VK_KHR_pipeline_binary. */
    uint8_t key1[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("kernel_gemm_v1", 14u, key1);
    VkPipeline fake_pipe = (VkPipeline)(uintptr_t)0x6001u;
    gm_pm4_fallback_reason_t reason = GM_PM4_FB_NONE;
    const gm_pm4_shader_entry_t *sh = gm_hotpath_ingest_vk_pipeline_binary(&router, fake_pipe, key1, &reason);
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    assert(sh != NULL);
    assert(atomic_load(&router.vk_bin_ingests) == 1ull);
    /* Second call hits VRAM cache without touching Vulkan again. */
    uint32_t prev_calls = mock.pipeline_binary_calls;
    assert(gm_hotpath_ingest_vk_pipeline_binary(&router, fake_pipe, key1, &reason) == sh);
    assert(mock.pipeline_binary_calls == prev_calls);

    /* Route & submit on dedicated compute queue. */
    gm_pm4_compute_eligibility_t elig = {
        .gc_version = router.gc_version,
        .shader = sh,
        .user_sgpr_count = 8u,
        .threadgroup_mem_bytes = 0u,
        .texture_count = 0u,
        .dedicated_compute_queue = true,
    };
    assert(gm_hotpath_select_compute_route(&router, &elig, &reason) == GM_ROUTE_PM4_COMPUTE);

    uint32_t ib_buf[256];
    gm_pm4_compute_encoder_t enc;
    assert(gm_pm4_compute_encoder_init_fixed(&enc, router.gc_version, ib_buf, 256u) == GM_PM4_OK);
    assert(gm_pm4_compute_set_shader(&enc, sh) == GM_PM4_OK);
    assert(gm_pm4_compute_set_threads(&enc, 64u, 1u, 1u) == GM_PM4_OK);
    assert(gm_pm4_compute_set_bda_arg(&enc, 0u, 0x300000000ull) == GM_PM4_OK);
    assert(gm_pm4_compute_dispatch_direct(&enc, 16u, 1u, 1u, false) == GM_PM4_OK);
    uint64_t seq = 0ull;
    assert(gm_hotpath_submit_compute_ib(&router, &enc, 1u, &seq) == GM_PM4_OK);
    assert(seq == 1ull && tr.last_hw_ip == RDNA4N_HW_IP_COMPUTE);
    /* Compute-only queue never dirties RADV KGQ state! */
    assert(!gm_hotpath_consume_radv_reemit(&router));

    /* Fail closed when dedicated compute queue is unavailable. */
    router.dedicated_compute_queue_ok = false;
    assert(gm_hotpath_select_compute_route(&router, &elig, &reason) != GM_ROUTE_PM4_COMPUTE);
    assert(reason == GM_PM4_FB_SHARED_QUEUE_FORBIDDEN);
    router.dedicated_compute_queue_ok = true;

    /* Fail closed when pipeline binary export is unavailable for an uncached shader. */
    mock.inject_pipeline_binary_fail = true;
    uint8_t key2[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("kernel_missing_bin", 18u, key2);
    assert(gm_hotpath_ingest_vk_pipeline_binary(&router, fake_pipe, key2, &reason) == NULL);
    assert(reason == GM_PM4_FB_UNCACHED_SHADER);
    assert(atomic_load(&router.vk_bin_fallbacks) == 1ull);
#else
    (void)sh;
#endif

    /* GARNET_NATIVE_PM4=0 kill-switch disables native compute PM4 cleanly. */
    gm_hotpath_router_destroy(&router);
    mock_vk_set_env(&mock, "GARNET_NATIVE_PM4", "0");
    gm_hotpath_router_init(&router, &dev, NULL, NULL, &cache, 0u, &sops);
    assert(!router.pm4_compute_enabled);
    gm_pm4_compute_eligibility_t killed_elig = { .dedicated_compute_queue = true };
    assert(gm_hotpath_select_compute_route(&router, &killed_elig, &reason) == GM_ROUTE_LEGACY_RADV);
    assert(reason == GM_PM4_FB_KILL_SWITCH);

    gm_hotpath_router_destroy(&router);
    gm_pm4_shader_cache_destroy(&cache);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_pm4_ws2d_modes_and_kgq_reemit_barrier(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);

    uint8_t code_heap[32768];
    gm_pm4_shader_cache_t cache;
    assert(gm_pm4_shader_cache_init(&cache, GM_PM4_GC_12_0_0_NAVI44,
                                    0x100000000ull, code_heap, sizeof(code_heap),
                                    32u, NULL) == GM_PM4_OK);

    /* Populate cached VS, PS, and Compute-2D shaders. */
    uint8_t bin[256];
    size_t bin_len = 0u;
    uint8_t k_cs[32], k_vs[32], k_ps[32];
    const gm_pm4_shader_entry_t *sh_cs = NULL, *sh_vs = NULL, *sh_ps = NULL;
    gm_pm4_sha256("ws2d_cs", 7u, k_cs);
    build_valid_vk_binary(bin, &bin_len, GM_PM4_STAGE_COMPUTE, 8u);
    assert(gm_pm4_shader_cache_ingest_vk_binary(&cache, k_cs, bin, bin_len, &sh_cs) == GM_PM4_OK);

    gm_pm4_sha256("ws2d_vs", 7u, k_vs);
    build_valid_vk_binary(bin, &bin_len, GM_PM4_STAGE_VS, 8u);
    assert(gm_pm4_shader_cache_ingest_vk_binary(&cache, k_vs, bin, bin_len, &sh_vs) == GM_PM4_OK);

    gm_pm4_sha256("ws2d_ps", 7u, k_ps);
    build_valid_vk_binary(bin, &bin_len, GM_PM4_STAGE_PS, 8u);
    assert(gm_pm4_shader_cache_ingest_vk_binary(&cache, k_ps, bin, bin_len, &sh_ps) == GM_PM4_OK);

    gm_pm4_ws2d_layer_t layer;
    memset(&layer, 0, sizeof(layer));
    layer.op = GM_PM4_WS2D_OP_SOLID_FILL;
    layer.blend = GM_PM4_WS2D_BLEND_OPAQUE;
    layer.filter = GM_PM4_WS2D_FILTER_NONE;
    layer.clip_rect = (gm_pm4_ws2d_rect_t){ 0u, 0u, 1920u, 1080u };
    layer.transform = gm_pm4_ws2d_identity_matrix();
    layer.opacity = 1.0f;

    gm_pm4_ws2d_pass_desc_t pass;
    memset(&pass, 0, sizeof(pass));
    pass.gc_version = GM_PM4_GC_12_0_0_NAVI44;
    pass.dst_mtl_format = GM_MTL_FMT_BGRA8_UNORM;
    pass.dst_gpu_va = 0x400000000ull;
    pass.dst_width = 1920u;
    pass.dst_height = 1080u;
    pass.dst_pitch_bytes = 1920u * 4u;
    pass.color_target_count = 1u;
    pass.sample_count = 1u;
    pass.layers = &layer;
    pass.layer_count = 1u;
    pass.compute_shader = sh_cs;
    pass.vs_shader = sh_vs;
    pass.ps_shader = sh_ps;

    mock_pm4_transport_t tr = { 0 };
    gm_hotpath_submit_ops_t sops = { &tr, mock_submit_ib, mock_wait_seq };

    /* 1. Default OFF (GARNET_NATIVE_PM4 unset) -> routes to Modern RADV. */
    gm_hotpath_router_t router;
    gm_hotpath_router_init(&router, &dev, NULL, NULL, &cache, 0u, &sops);
    assert(!router.pm4_compute_enabled && !router.pm4_ws_enabled);
    gm_pm4_fallback_reason_t reason = GM_PM4_FB_NONE;
    assert(gm_hotpath_select_render_route(&router, true, &pass, &reason) == GM_ROUTE_MODERN_RADV);
    assert(reason == GM_PM4_FB_KILL_SWITCH);

    /* 1b. GARNET_NATIVE_PM4=1 alone still leaves WS2D OFF until GARNET_NATIVE_PM4_WS=1. */
    gm_hotpath_router_destroy(&router);
    mock_vk_set_env(&mock, "GARNET_NATIVE_PM4", "1");
    gm_hotpath_router_init(&router, &dev, NULL, NULL, &cache, 0u, &sops);
    assert(router.pm4_compute_enabled && !router.pm4_ws_enabled);
    assert(gm_hotpath_select_render_route(&router, true, &pass, &reason) == GM_ROUTE_MODERN_RADV);
    assert(reason == GM_PM4_FB_WS2D_OPT_IN_REQUIRED);

    /* 2. Opt-in Compute-2D mode: runs on COMPUTE IP, does NOT set KGQ reemit flag. */
    gm_hotpath_router_destroy(&router);
    mock_vk_set_env(&mock, "GARNET_NATIVE_PM4", "1");
    mock_vk_set_env(&mock, "GARNET_NATIVE_PM4_WS", "1");
    mock_vk_set_env(&mock, "GARNET_NATIVE_PM4_WS_MODE", "compute");
    gm_hotpath_router_init(&router, &dev, NULL, NULL, &cache, 0u, &sops);
    assert(router.pm4_ws_enabled && router.ws_pm4_mode == GM_PM4_WS2D_MODE_COMPUTE_2D);
    pass.mode = router.ws_pm4_mode;
    assert(gm_hotpath_select_render_route(&router, true, &pass, &reason) == GM_ROUTE_PM4_WS2D_COMPUTE);

    gm_pm4_ws2d_build_result_t res;
    uint64_t seq = 0ull;
    assert(gm_hotpath_submit_ws2d_pass(&router, &pass, 1u, &res, &reason, &seq) == GM_PM4_OK);
    assert(res.hw_ip_type == RDNA4N_HW_IP_COMPUTE);
    assert(!res.needs_radv_full_state_reemit);
    assert(!gm_hotpath_consume_radv_reemit(&router));
    assert(atomic_load(&router.pm4_ws2d_compute_passes) == 1ull);

    /* 3. Opt-in KGQ mode: runs on GFX IP and MUST latch needs_radv_full_state_reemit! */
    gm_hotpath_router_destroy(&router);
    mock_vk_set_env(&mock, "GARNET_NATIVE_PM4_WS_MODE", "kgq");
    gm_hotpath_router_init(&router, &dev, NULL, NULL, &cache, 0u, &sops);
    assert(router.ws_pm4_mode == GM_PM4_WS2D_MODE_GFX_KGQ);
    pass.mode = router.ws_pm4_mode;
    assert(gm_hotpath_select_render_route(&router, true, &pass, &reason) == GM_ROUTE_PM4_WS2D_KGQ);

    assert(gm_hotpath_submit_ws2d_pass(&router, &pass, 1u, &res, &reason, &seq) == GM_PM4_OK);
    assert(res.hw_ip_type == RDNA4N_HW_IP_GFX);
    assert(res.needs_radv_full_state_reemit);
    assert(atomic_load(&router.pm4_ws2d_kgq_passes) == 1ull);

    /* Subsequent RADV pass atomically consumes the barrier flag once. */
    assert(gm_hotpath_consume_radv_reemit(&router) == true);
    assert(atomic_load(&router.radv_state_reemits) == 1ull);
    assert(gm_hotpath_consume_radv_reemit(&router) == false);

    /* 4. Unsupported WS2D pass (Gaussian blur) auto-falls back to Modern RADV. */
    layer.filter = GM_PM4_WS2D_FILTER_GAUSSIAN_BLUR;
    assert(gm_hotpath_select_render_route(&router, true, &pass, &reason) == GM_ROUTE_MODERN_RADV);
    assert(reason == GM_PM4_FB_WS2D_COMPLEX_FILTER);

    gm_hotpath_router_destroy(&router);
    gm_pm4_shader_cache_destroy(&cache);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

/* ---- Regression Tests for Audit Fixes ---- */

typedef struct {
    char     events[32][32];
    uint32_t event_count;
    uint64_t next_radv_tok;
    uint64_t next_pm4_seq;
} order_log_t;

static int order_submit_radv(void *ctx, VkCommandBuffer cmd, uint64_t *out_tok) {
    order_log_t *log = (order_log_t *)ctx;
    uint64_t tok = ++log->next_radv_tok;
    snprintf(log->events[log->event_count++], 32u, "RADV_SUB:%llu:%lx",
             (unsigned long long)tok, (unsigned long)(uintptr_t)cmd);
    if (out_tok) *out_tok = tok;
    return 0;
}

static int order_wait_radv(void *ctx, uint64_t tok) {
    order_log_t *log = (order_log_t *)ctx;
    snprintf(log->events[log->event_count++], 32u, "RADV_WAIT:%llu",
             (unsigned long long)tok);
    return 0;
}

static int order_submit_pm4(void *ctx, uint32_t hw_ip, uint32_t ctx_id,
                            const uint32_t *ib_dw, uint32_t len_dw, uint64_t *out_seq) {
    (void)ctx_id; (void)ib_dw; (void)len_dw;
    order_log_t *log = (order_log_t *)ctx;
    uint64_t seq = ++log->next_pm4_seq;
    snprintf(log->events[log->event_count++], 32u, "PM4_SUB:%u:%llu",
             hw_ip, (unsigned long long)seq);
    if (out_seq) *out_seq = seq;
    return 0;
}

static int order_wait_pm4(void *ctx, uint32_t hw_ip, uint64_t seq, uint64_t timeout_ns) {
    (void)timeout_ns;
    order_log_t *log = (order_log_t *)ctx;
    snprintf(log->events[log->event_count++], 32u, "PM4_WAIT:%u:%llu",
             hw_ip, (unsigned long long)seq);
    return 0;
}

static void test_cb_segment_ordering_and_ib_ring(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    order_log_t log;
    memset(&log, 0, sizeof(log));
    gm_hotpath_submit_ops_t sops = { &log, order_submit_pm4, order_wait_pm4 };
    gm_cb_seg_radv_ops_t rops = { &log, order_submit_radv, order_wait_radv };

    gm_hotpath_router_t router;
    gm_hotpath_router_init(&router, &dev, NULL, NULL, NULL, 0u, &sops);

    /* (a1) Uncommitted CB with queued RADV + PM4 segments executes ZERO GPU work on destroy. */
    gm_cb_seg_queue_t uncommitted;
    gm_cb_seg_queue_init(&uncommitted);
    uint32_t dummy_ib[8] = { 0xC0001000u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    assert(gm_cb_seg_push_radv(&uncommitted, (VkCommandBuffer)(uintptr_t)0xA001u));
    assert(gm_cb_seg_push_pm4(&uncommitted, dummy_ib, 8u, RDNA4N_HW_IP_COMPUTE, 1u, false));
    gm_cb_seg_queue_destroy(&uncommitted);
    assert(log.event_count == 0u);

    /* (a2) Committed CB executes RADV -> WAIT_RADV -> PM4(KGQ) -> WAIT_PM4 -> RADV strictly in order. */
    gm_cb_seg_queue_t q;
    gm_cb_seg_queue_init(&q);
    assert(gm_cb_seg_push_radv(&q, (VkCommandBuffer)(uintptr_t)0xB001u));
    assert(gm_cb_seg_push_pm4(&q, dummy_ib, 8u, RDNA4N_HW_IP_GFX, 1u, true));
    assert(gm_cb_seg_push_radv(&q, (VkCommandBuffer)(uintptr_t)0xB002u));
    assert(gm_cb_seg_queue_execute(&q, &router, &rops, UINT64_C(1000000000)) == GM_PM4_OK);

    assert(q.executed_radv_segs == 2u);
    assert(q.executed_pm4_segs == 1u);
    assert(q.radv_to_pm4_waits == 1u);
    assert(q.pm4_to_radv_waits == 1u);
    assert(log.event_count == 5u);
    assert(strcmp(log.events[0], "RADV_SUB:1:b001") == 0);
    assert(strcmp(log.events[1], "RADV_WAIT:1") == 0);
    assert(strcmp(log.events[2], "PM4_SUB:0:1") == 0);
    assert(strcmp(log.events[3], "PM4_WAIT:0:1") == 0);
    assert(strcmp(log.events[4], "RADV_SUB:2:b002") == 0);
    /* KGQ PM4 segment inside CB commit must latch needs_radv_full_state_reemit! */
    assert(gm_hotpath_consume_radv_reemit(&router) == true);
    gm_cb_seg_queue_destroy(&q);

    /* (a3) IB ring wrap-full protection refuses overwriting unretired IBs, then recovers on reclaim. */
    gm_pm4_ib_ring_t ring;
    gm_pm4_ib_ring_init(&ring, 1024u); /* 4 x 256B aligned slots */
    uint32_t off = 0u, tok1 = 0u, tok2 = 0u, tok3 = 0u;
    assert(gm_pm4_ib_ring_alloc(&ring, 512u, &off, &tok1) && off == 0u);
    gm_pm4_ib_ring_commit(&ring, tok1, RDNA4N_HW_IP_COMPUTE, 10ull);
    assert(gm_pm4_ib_ring_alloc(&ring, 512u, &off, &tok2) && off == 512u);
    gm_pm4_ib_ring_commit(&ring, tok2, RDNA4N_HW_IP_COMPUTE, 20ull);
    /* Ring is now 100% full with unretired seqs 10 & 20: wrap alloc MUST fail closed! */
    assert(!gm_pm4_ib_ring_alloc(&ring, 256u, &off, &tok3));
    assert(ring.full_fallbacks == 1ull);
    /* Reclaiming seq 10 frees [0..512), allowing wrapped allocation at offset 0. */
    assert(gm_pm4_ib_ring_reclaim(&ring, RDNA4N_HW_IP_COMPUTE, 10ull) == 1u);
    assert(gm_pm4_ib_ring_alloc(&ring, 256u, &off, &tok3) && off == 0u);
    gm_pm4_ib_ring_abort(&ring, tok3);
    assert(gm_pm4_ib_ring_reclaim(&ring, RDNA4N_HW_IP_COMPUTE, 20ull) == 1u);
    assert(ring.in_use == 0u);
    gm_pm4_ib_ring_destroy(&ring);

    gm_hotpath_router_destroy(&router);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_shader_object_mandatory_procs_and_unbind(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(gm_so_is_enabled(&dev));

    /* (b1) Missing vkCmdSetVertexInputEXT or vkCmdSetRasterizerDiscardEnable MUST disable shader objects. */
    PFN_vkCmdSetVertexInputEXT saved_vi = dev.vk.cmd_set_vertex_input;
    dev.vk.cmd_set_vertex_input = NULL;
    assert(!gm_so_is_enabled(&dev));
    dev.vk.cmd_set_vertex_input = saved_vi;
    assert(gm_so_is_enabled(&dev));

    PFN_vkCmdSetRasterizerDiscardEnable saved_rd = dev.vk.cmd_set_rasterizer_discard_enable;
    dev.vk.cmd_set_rasterizer_discard_enable = NULL;
    assert(!gm_so_is_enabled(&dev));
    dev.vk.cmd_set_rasterizer_discard_enable = saved_rd;
    assert(gm_so_is_enabled(&dev));

    PFN_vkCmdSetLogicOpEnableEXT saved_lo = dev.vk.cmd_set_logic_op_enable;
    dev.vk.cmd_set_logic_op_enable = NULL;
    assert(!gm_so_is_enabled(&dev));
    dev.vk.cmd_set_logic_op_enable = saved_lo;

    /* (b2) Emit all mandatory VUID-vkCmdDraw-None-086xx states and verify unbind on pipeline switch. */
    VkCommandBuffer fake_cmd = (VkCommandBuffer)(uintptr_t)0x5100u;
    VkViewport vp = { 0.0f, 1080.0f, 1920.0f, -1080.0f, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { 1920u, 1080u } };
    assert(gm_so_cmd_emit_mandatory_state(&dev, fake_cmd, 1u, &vp, 1u, &sc,
                                          false, false, VK_SAMPLE_COUNT_1_BIT,
                                          0xFFFFFFFFu, false, false));
    assert(mock.so_viewport_count_calls == 1u);
    assert(mock.so_scissor_count_calls == 1u);
    assert(mock.so_vertex_input_calls == 1u);
    assert(mock.so_rasterizer_discard_calls == 1u);
    assert(mock.so_depth_bias_enable_calls == 1u);
    assert(mock.eds3_sample_mask_calls == 1u);
    assert(mock.so_alpha_to_one_calls == 1u);
    assert(mock.so_logic_op_enable_calls == 1u);

    assert(gm_so_cmd_unbind_graphics(&dev, fake_cmd));
    assert(mock.unbind_shaders_calls == 1u);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_desc_buffer_exhaustion_blocks_unbound_draw(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_desc_buf_mgr_t db_mgr;
    /* Tiny 1024B resource ring to force deterministic exhaustion. */
    assert(gm_db_mgr_init(&db_mgr, &dev, 1024u, 1024u) == VK_SUCCESS);
    assert(gm_db_get_mode(&db_mgr) == GM_DB_MODE_DESCRIPTOR_BUFFER);

    gm_hotpath_router_t router;
    gm_hotpath_router_init(&router, &dev, NULL, &db_mgr, NULL, 0u, NULL);

    gm_db_slice_t s1, s2, s3;
    assert(gm_hotpath_prepare_desc_buf_slice(&router, 512u, &s1));
    assert(gm_hotpath_prepare_desc_buf_slice(&router, 512u, &s2));
    /* Ring is now exhausted: prepare MUST return false so encoder blocks draw/dispatch! */
    assert(!gm_hotpath_prepare_desc_buf_slice(&router, 256u, &s3));

    /* After submitting and reclaiming serial 1, ring recovers and slice succeeds again. */
    gm_hotpath_note_submit_serial(&router, 1ull);
    (void)gm_hotpath_reap_completed_serial(&router, 1ull);
    assert(gm_hotpath_prepare_desc_buf_slice(&router, 256u, &s3));

    gm_hotpath_router_destroy(&router);
    gm_db_mgr_destroy(&db_mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_unified_layout_raw_memory_barrier(void) {
    gm_image_layout_tracker_t tr;
    gm_dr_tracker_init(&tr, (VkImage)(uintptr_t)0xCAFEu, VK_IMAGE_ASPECT_COLOR_BIT, true);

    /* First use as COLOR_ATT transitions UNDEFINED -> GENERAL. */
    VkImageMemoryBarrier2 b;
    assert(gm_dr_needs_memory_barrier(&tr, GM_LAYOUT_USE_COLOR_ATT));
    assert(gm_dr_plan_layout_transition(&tr, GM_LAYOUT_USE_COLOR_ATT, false, &b));
    assert(b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && b.newLayout == VK_IMAGE_LAYOUT_GENERAL);

    /* Next use as SHADER_READ after COLOR_ATT write MUST emit a GENERAL->GENERAL RAW barrier! */
    assert(gm_dr_needs_memory_barrier(&tr, GM_LAYOUT_USE_SHADER_READ));
    assert(gm_dr_plan_layout_transition(&tr, GM_LAYOUT_USE_SHADER_READ, false, &b));
    assert(b.oldLayout == VK_IMAGE_LAYOUT_GENERAL && b.newLayout == VK_IMAGE_LAYOUT_GENERAL);
    assert((b.srcAccessMask & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) != 0u);
    assert((b.dstAccessMask & VK_ACCESS_2_SHADER_SAMPLED_READ_BIT) != 0u);

    /* Consecutive SHADER_READ -> SHADER_READ (pure RAR) elides the barrier cleanly. */
    assert(!gm_dr_needs_memory_barrier(&tr, GM_LAYOUT_USE_SHADER_READ));
    assert(!gm_dr_plan_layout_transition(&tr, GM_LAYOUT_USE_SHADER_READ, false, &b));
}

static void test_memoryless_sampled_rejection_and_non_elf_binary(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock.expose_lazy_mem_type = true;

    /* Simulate Mesa RADV radv_shader_serialize() opaque blob (neither GM_PM4_VKBIN nor ELF64). */
    const uint8_t radv_opaque_blob[96] = { 'R', 'A', 'D', 'V', 0x01, 0x02, 0x03, 0x04 };
    mock.mock_pipeline_binary = radv_opaque_blob;
    mock.mock_pipeline_binary_len = sizeof(radv_opaque_blob);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* (e1) Memoryless + SAMPLED_BIT without dynamic_rendering_local_read MUST fail closed. */
    gm_memoryless_req_t mreq = {
        .storage_mode = GM_MTL_STORAGE_MEMORYLESS,
        .requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .memory_type_bits = 0xFu,
        .sample_count = 1u,
        .is_depth_stencil = false,
        .allow_input_attachment = false,
    };
    gm_memoryless_plan_t mplan;
    assert(!gm_memoryless_plan(&dev.mem_props, &mreq, &mplan));
    assert(!mplan.valid);

    /* (e2) Non-ELF / RADV serialized pipeline binary MUST fail closed cleanly to RADV fallback. */
    uint8_t code_heap[8192];
    gm_pm4_shader_cache_t cache;
    assert(gm_pm4_shader_cache_init(&cache, GM_PM4_GC_12_0_0_NAVI44,
                                    0x100000000ull, code_heap, sizeof(code_heap),
                                    8u, NULL) == GM_PM4_OK);
    gm_hotpath_router_t router;
    gm_hotpath_router_init(&router, &dev, NULL, NULL, &cache, 0u, NULL);

    uint8_t key[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256("radv_serialized_kernel", 22u, key);
    gm_pm4_fallback_reason_t reason = GM_PM4_FB_NONE;
    assert(gm_hotpath_ingest_vk_pipeline_binary(&router, (VkPipeline)(uintptr_t)0x9001u,
                                                key, &reason) == NULL);
    assert(reason == GM_PM4_FB_UNCACHED_SHADER);
    assert(atomic_load(&router.vk_bin_fallbacks) >= 1ull);

    gm_hotpath_router_destroy(&router);
    gm_pm4_shader_cache_destroy(&cache);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

int main(void) {
    assert(gm_hotpath_parse_ws_mode(NULL) == GM_PM4_WS2D_MODE_COMPUTE_2D);
    assert(gm_hotpath_parse_ws_mode("compute") == GM_PM4_WS2D_MODE_COMPUTE_2D);
    assert(gm_hotpath_parse_ws_mode("kgq") == GM_PM4_WS2D_MODE_GFX_KGQ);
    assert(gm_hotpath_derive_gc_version(0x7590u) == GM_PM4_GC_12_0_0_NAVI44);
    assert(gm_hotpath_derive_gc_version(0x7550u) == GM_PM4_GC_12_0_1_NAVI48);

    test_modern_radv_and_serial_retirement();
    test_kill_switches_disable_modern_paths();
    test_pm4_compute_and_pipeline_binary_ingestion();
    test_pm4_ws2d_modes_and_kgq_reemit_barrier();
    test_cb_segment_ordering_and_ib_ring();
    test_shader_object_mandatory_procs_and_unbind();
    test_desc_buffer_exhaustion_blocks_unbound_draw();
    test_unified_layout_raw_memory_barrier();
    test_memoryless_sampled_rejection_and_non_elf_binary();
    printf("PASS test-core-hotpath-wiring\n");
    return 0;
}
