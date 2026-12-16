/*
 * test-core-binding-encode.c - Linux ASan+UBSan behavioral test suite for
 * gm_binding_encode, gm_render_compute_encode, and gm_states_residency:
 * ABI v4 Set-0 packing, Set-1 fence-gated bindless heap slot recycling,
 * draw-state & backing_gen cache invalidation, continuation LOAD_OP_LOAD
 * suppression, read-only NoCopy rejection failing CB, Metal 4 Suspending/Resuming
 * pass-chain lowering, occlusion query pool, copyFromTensor:, Private indirect
 * dispatch, and O(1) buffer-only residency snapshot per-dispatch checks.
 */
#include "mock_vk_device.h"
#include "core/gm_render_compute_encode.h"
#include "core/gm_states_residency.h"

#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static uint32_t g_tensor_copy_invocations = 0u;
static uint32_t g_tensor_copy_regions = 0u;
static VKAPI_ATTR void VKAPI_CALL count_batched_copy_buf(VkCommandBuffer c, VkBuffer s, VkBuffer d,
                                                         uint32_t rc, const VkBufferCopy *r) {
    (void)c; (void)s; (void)d; (void)r;
    g_tensor_copy_invocations++;
    g_tensor_copy_regions += rc;
}

static void test_bindless_fence_gated_recycling(void) {
    gm_bindless_heap_t h;
    assert(gm_bindless_heap_init(&h, 16u) == 0);

    uint32_t s0 = gm_bindless_heap_alloc(&h, 0u);
    uint32_t s1 = gm_bindless_heap_alloc(&h, 0u);
    assert(s0 >= 1u && s1 >= 1u && s0 != UINT32_MAX && s1 != UINT32_MAX && s0 != s1);

    /* Retire s0 at serial 5: must NOT be reused while completed_serial < 5. */
    gm_bindless_heap_retire(&h, s0, 5u);
    assert(gm_bindless_heap_reap(&h, 4u) == 0u);
    uint32_t s2 = gm_bindless_heap_alloc(&h, 4u);
    assert(s2 != s0 && s2 != s1);

    /* Once GPU reaches serial 5, s0 is safely recycled with zero Set-1 UAF. */
    assert(gm_bindless_heap_reap(&h, 5u) == 1u);
    gm_bindless_heap_destroy(&h);
}

static void test_draw_cache_backing_gen_and_continuation(void) {
    gm_draw_cache_t dc;
    gm_draw_cache_reset(&dc);

    assert(!gm_draw_cache_bind_pipeline(&dc, VK_NULL_HANDLE)); /* Shader-object path must never bind NULL VkPipeline */
    assert(gm_draw_cache_bind_pipeline(&dc, (VkPipeline)0x100));
    assert(!gm_draw_cache_bind_pipeline(&dc, (VkPipeline)0x100)); /* Deduped */

    assert(gm_draw_cache_bind_vb(&dc, 0u, 0xA0, 0u, 1u));
    assert(!gm_draw_cache_bind_vb(&dc, 0u, 0xA0, 0u, 1u)); /* Deduped */
    /* Promotion/demotion bumps backing_gen 1 -> 2 -> forces re-bind! */
    assert(gm_draw_cache_bind_vb(&dc, 0u, 0xA0, 0u, 2u));

    assert(gm_draw_cache_bind_ib(&dc, (VkBuffer)0xB0, 0u, 1u, VK_INDEX_TYPE_UINT32));
    assert(!gm_draw_cache_bind_ib(&dc, (VkBuffer)0xB0, 0u, 1u, VK_INDEX_TYPE_UINT32));
    assert(gm_draw_cache_bind_ib(&dc, (VkBuffer)0xB0, 0u, 2u, VK_INDEX_TYPE_UINT32));

    uint32_t push[4] = { 1u, 2u, 3u, 4u };
    assert(gm_draw_cache_push_constants_changed(&dc, VK_SHADER_STAGE_VERTEX_BIT, push, sizeof(push)));
    assert(!gm_draw_cache_push_constants_changed(&dc, VK_SHADER_STAGE_VERTEX_BIT, push, sizeof(push)));
    push[3] = 5u;
    assert(gm_draw_cache_push_constants_changed(&dc, VK_SHADER_STAGE_VERTEX_BIT, push, sizeof(push)));

    /* Continuation LOAD_OP_LOAD suppression for absent depth/stencil aspects. */
    assert(gm_continuation_load_op(false, VK_ATTACHMENT_LOAD_OP_LOAD) == VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    assert(gm_continuation_load_op(true, VK_ATTACHMENT_LOAD_OP_LOAD) == VK_ATTACHMENT_LOAD_OP_LOAD);

    /* Stage backing_gen sync detects promotion without ObjC messaging. */
    gm_managed_buf_t mb;
    memset(&mb, 0, sizeof(mb));
    mb.vram_buf = (VkBuffer)0x900;
    mb.vram_va = 0x55550000ull;
    mb.active_buf = (VkBuffer)0x900;
    mb.active_va = 0x55550000ull;
    mb.managed_dual = true;
    atomic_init(&mb.backing_gen, 2u);

    gm_stage_slots_t st;
    memset(&st, 0, sizeof(st));
    st.buf_mask = 1u;
    st.bufs[0] = (gm_buf_slot_t){
        .buf_id = 1u, .vk_buf = (VkBuffer)0x100, .gpu_va = 0x11110000ull,
        .backing_gen = 1u, .managed = &mb,
    };
    dc.dirty = 0u;
    assert(gm_stage_sync_backing_gen(&st, &dc, GM_DIRTY_VSTAGE));
    assert(st.bufs[0].backing_gen == 2u);
    assert(st.bufs[0].vk_buf == (VkBuffer)0x900);
    assert(st.bufs[0].gpu_va == 0x55550000ull);
    assert((dc.dirty & GM_DIRTY_VSTAGE) != 0u);

    /* ABI v4 Set-0 stage packing uses internal non-pinning VA. */
    rdna4x_v4_stage_inputs_t v4in;
    gm_pack_v4_stage_inputs(&st, 0x1000ull, 0x2000ull, 0x3000ull, &v4in);
    assert(v4in.buf_gpu_addr[0] == 0x55550000ull);
    assert(v4in.arg_table_addr == 0x2000ull);
    assert(v4in.private_arena_addr == 0x3000ull);
    assert(!atomic_load(&mb.bda_pinned));
}

static void test_readonly_nocopy_rejection_and_m4_features(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_cb_state_t cb;
    gm_cb_state_init(&cb, 1u, (VkCommandBuffer)1);

    /* Render target read-only rejection fails CB. */
    bool ro_colors[2] = { false, true };
    assert(!gm_render_validate_attachments(&cb, ro_colors, 2u, false, false));
    assert(cb.status == GM_CB_STATUS_ERROR);

    /* Compute writable read-only NoCopy slot fails CB. */
    gm_cb_state_init(&cb, 2u, (VkCommandBuffer)1);
    gm_pipeline_mgr_t pmgr;
    gm_pipeline_mgr_init(&pmgr, &vkd, 4);
    gm_compute_pso_fast_t cpso;
    memset(&cpso, 0, sizeof(cpso));
    cpso.base_pipeline = (VkPipeline)0x200;
    gm_stage_slots_t cslots;
    memset(&cslots, 0, sizeof(cslots));
    cslots.buf_mask = 1u;
    cslots.bufs[0].read_only = true;
    uint32_t grid[3] = { 4u, 1u, 1u }, local[3] = { 64u, 1u, 1u };
    assert(!gm_compute_record_dispatch(&vkd, &pmgr, &cb, &cpso, &cslots, 1u,
                                       NULL, VK_NULL_HANDLE, VK_NULL_HANDLE,
                                       (VkCommandBuffer)1, grid, local, 0u, NULL));
    assert(cb.status == GM_CB_STATUS_ERROR);

    /* Blit copy/fill into read-only NoCopy buffer fails CB. */
    gm_cb_state_init(&cb, 3u, (VkCommandBuffer)1);
    assert(!gm_blit_record_copy_buffer(&vkd, &cb, (VkCommandBuffer)1,
                                       (VkBuffer)1, 0u, 64u, (VkBuffer)2, 0u, 64u, true, 64u));
    assert(cb.status == GM_CB_STATUS_ERROR);

    /* Metal 4 dispatchThreadsWithIndirectBuffer: supports BOTH Shared and Private buffers. */
    gm_cb_state_init(&cb, 4u, (VkCommandBuffer)1);
    assert(gm_compute_record_indirect_dispatch(&vkd, &cb, (VkCommandBuffer)1,
                                               (VkBuffer)0x300, 0u, 64u, true));
    assert(mock.dispatch_indirect_calls == 1u);
    assert(cb.status == GM_CB_STATUS_NOT_ENQUEUED);

    /* Metal 4 copyFromTensor: emits batched vkCmdCopyBuffer regions (4 spans -> 1 call). */
    uint64_t ext[2] = { 8u, 4u };
    uint64_t sstr[2] = { 4u, 32u };
    uint64_t dstr[2] = { 4u, 64u };
    uint32_t nreg = 0u;
    PFN_vkCmdCopyBuffer saved_copy = vkd.vk.cmd_copy_buffer;
    g_tensor_copy_invocations = 0u;
    g_tensor_copy_regions = 0u;
    vkd.vk.cmd_copy_buffer = count_batched_copy_buf;
    assert(gm_blit_record_tensor_copy(&vkd, &cb, (VkCommandBuffer)1,
                                      (VkBuffer)1, 0u, 1024u, (VkBuffer)2, 0u, 1024u, false,
                                      2u, ext, sstr, dstr, 4u, &nreg));
    vkd.vk.cmd_copy_buffer = saved_copy;
    assert(nreg == 4u);
    assert(g_tensor_copy_invocations == 1u && g_tensor_copy_regions == 4u);

    /* Shader-object draw with VK_NULL_HANDLE pipeline must NOT call vkCmdBindPipeline. */
    gm_draw_cache_t so_dc;
    gm_draw_cache_reset(&so_dc);
    gm_stage_slots_t empty_slots;
    memset(&empty_slots, 0, sizeof(empty_slots));
    uint32_t bind_before = mock.bind_pipe_calls;
    uint32_t draw_before = mock.draw_calls;
    assert(gm_render_record_draw(&vkd, &cb, &so_dc, &empty_slots, &empty_slots,
                                 0u, 0u, VK_NULL_HANDLE, (VkCommandBuffer)1,
                                 6u, 1u, 0u, 0u));
    assert(mock.bind_pipe_calls == bind_before);
    assert(mock.draw_calls == draw_before + 1u);

    /* Metal 4 Suspending / Resuming pass-chain lowering. */
    gm_m4_pass_node_t chain[3] = {
        { .pass_signature = 0xAA, .role = GM_M4_PASS_SUSPENDING,
          .load_op = VK_ATTACHMENT_LOAD_OP_CLEAR, .store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .has_msaa_resolve = true },
        { .pass_signature = 0xAA, .role = GM_M4_PASS_BOTH,
          .load_op = VK_ATTACHMENT_LOAD_OP_CLEAR, .store_op = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .has_msaa_resolve = true },
        { .pass_signature = 0xAA, .role = GM_M4_PASS_RESUMING,
          .load_op = VK_ATTACHMENT_LOAD_OP_CLEAR, .store_op = VK_ATTACHMENT_STORE_OP_STORE,
          .has_msaa_resolve = true },
    };
    gm_m4_pass_lowered_t lowered[3];
    assert(gm_m4_lower_pass_chain(chain, 3u, lowered));
    assert(lowered[0].eff_load_op == VK_ATTACHMENT_LOAD_OP_CLEAR);
    assert(lowered[0].eff_store_op == VK_ATTACHMENT_STORE_OP_STORE);
    assert(!lowered[0].emit_msaa_resolve);
    assert(lowered[1].eff_load_op == VK_ATTACHMENT_LOAD_OP_LOAD);
    assert(lowered[1].eff_store_op == VK_ATTACHMENT_STORE_OP_STORE);
    assert(!lowered[1].emit_msaa_resolve);
    assert(lowered[2].eff_load_op == VK_ATTACHMENT_LOAD_OP_LOAD);
    assert(lowered[2].eff_store_op == VK_ATTACHMENT_STORE_OP_STORE);
    assert(lowered[2].emit_msaa_resolve);

    /* Mismatched signature in chain is rejected. */
    chain[2].pass_signature = 0xBB;
    assert(!gm_m4_lower_pass_chain(chain, 3u, lowered));

    /* Occlusion query pool Boolean & Counting resolve. */
    gm_occ_t occ;
    gm_occ_init(&occ, 64u);
    assert(gm_occ_set(&occ, GM_VIS_MODE_BOOLEAN, 0u));
    uint32_t qidx = 99u;
    assert(gm_occ_on_draw(&occ, &qidx) && qidx == 0u);
    assert(gm_occ_end(&occ, &qidx) && qidx == 0u);
    assert(gm_occ_set(&occ, GM_VIS_MODE_COUNTING, 8u));
    assert(gm_occ_on_draw(&occ, &qidx) && qidx == 1u);
    assert(gm_occ_end(&occ, &qidx) && qidx == 1u);
    uint64_t raw[2] = { 42u, 17u };
    uint64_t out_u64[8] = { 0 };
    gm_occ_resolve(&occ, raw, out_u64, 8u);
    assert(out_u64[0] == 1u);
    assert(out_u64[1] == 17u);

    gm_pipeline_mgr_destroy(&pmgr);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_residency_o1_buffer_only_fast_path(void) {
    /* Validates P0 fix: 2,000 resident buffers trigger ZERO per-dispatch scan
     * until a non-async texture or heap is added, and return to O(1) skip once removed. */
    gm_residency_snapshot_t rs;
    gm_residency_init(&rs);

    for (uintptr_t i = 1u; i <= 2000u; ++i) {
        assert(gm_residency_add_typed(&rs, i, GM_RES_KIND_BUFFER));
    }
    assert(rs.count == 2000u);
    assert(rs.buffer_count == 2000u);
    assert(!rs.has_non_async_textures);
    assert(!rs.has_heaps);
    assert(!gm_residency_needs_per_dispatch_scan(&rs));

    /* Async texture still needs no per-dispatch scan. */
    assert(gm_residency_add_typed(&rs, 0x10001u, GM_RES_KIND_TEXTURE_ASYNC));
    assert(!gm_residency_needs_per_dispatch_scan(&rs));

    /* Adding a non-async texture flips has_non_async_textures and populates side array. */
    uint64_t gen_before = rs.generation;
    assert(gm_residency_add_typed(&rs, 0x20001u, GM_RES_KIND_TEXTURE_NON_ASYNC));
    assert(rs.generation > gen_before);
    assert(rs.has_non_async_textures);
    assert(rs.non_async_tex_count == 1u);
    assert(rs.non_async_textures[0] == 0x20001u);
    assert(gm_residency_needs_per_dispatch_scan(&rs));

    /* Adding a heap sets has_heaps and populates heap side array. */
    assert(gm_residency_add_typed(&rs, 0x30001u, GM_RES_KIND_HEAP));
    assert(rs.has_heaps && rs.heap_count == 1u && rs.heaps[0] == 0x30001u);

    const gm_residency_snapshot_t *list[1] = { &rs };
    assert(gm_residency_list_needs_per_dispatch_scan(list, 1u));

    /* Removing both restores O(1) skip cleanly while keeping all 2,000 buffers resident. */
    assert(gm_residency_remove(&rs, 0x20001u));
    assert(!rs.has_non_async_textures && rs.non_async_tex_count == 0u);
    assert(gm_residency_needs_per_dispatch_scan(&rs)); /* heap still present */

    assert(gm_residency_remove(&rs, 0x30001u));
    assert(!rs.has_heaps && rs.heap_count == 0u);
    assert(!gm_residency_needs_per_dispatch_scan(&rs));
    assert(!gm_residency_list_needs_per_dispatch_scan(list, 1u));
    assert(rs.buffer_count == 2000u);

    /* Attaching non-empty residency set marks global managed drain while staying PM4-eligible. */
    gm_cb_state_t cb;
    gm_cb_state_init(&cb, 9u, (VkCommandBuffer)9);
    gm_residency_attach_to_cb(&rs, &cb);
    assert(cb.needs_global_managed_drain);
    assert(!cb.uses_indirect_argbuf_or_rt);

    gm_residency_destroy(&rs);

    /* Pre-sized unique commit + heap-texture-aware O(1) scan gate. */
    gm_residency_snapshot_t rs_u;
    gm_residency_init(&rs_u);
    assert(gm_residency_reserve(&rs_u, 2001u));
    assert(rs_u.cap >= 2001u);
    for (uintptr_t i = 1u; i <= 2000u; ++i) {
        assert(gm_residency_add_typed_unique(&rs_u, i, GM_RES_KIND_BUFFER));
    }
    assert(gm_residency_add_typed_unique(&rs_u, 0x40001u, GM_RES_KIND_HEAP));
    assert(rs_u.count == 2001u && rs_u.buffer_count == 2000u && rs_u.heap_count == 1u);
    assert(rs_u.has_heaps && !rs_u.has_non_async_textures);
    /* Legacy scan stays true for heaps; _ex skips scan when all resident heaps are buffer-only. */
    assert(gm_residency_needs_per_dispatch_scan(&rs_u));
    assert(!gm_residency_needs_per_dispatch_scan_ex(&rs_u, false));
    assert(gm_residency_needs_per_dispatch_scan_ex(&rs_u, true));
    /* Non-async texture still triggers per-dispatch scan even with buffer-only heaps. */
    assert(gm_residency_add_typed_unique(&rs_u, 0x50001u, GM_RES_KIND_TEXTURE_NON_ASYNC));
    assert(gm_residency_needs_per_dispatch_scan_ex(&rs_u, false));
    gm_residency_destroy(&rs_u);
}

static void test_v021_unaligned_fill_and_constexpr_sampler_mgr(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    /* 1. Unaligned fillBuffer (head=1B + interior=8B + tail=2B) uses staging copy + aligned fill. */
    gm_cb_state_t cb;
    gm_cb_state_init(&cb, 42u, (VkCommandBuffer)42);
    uint64_t copies_before = mock.copy_buf_calls;
    uint64_t fills_before = mock.fill_buf_calls;
    gm_blit_record_fill_buffer_staged(&vkd, &cb, (VkCommandBuffer)42,
                                      (VkBuffer)0x5001, 3ull, 64ull, false, 11ull, 0x5Au,
                                      (VkBuffer)0x5002, 0ull);
    assert(mock.unaligned_fill_errors == 0u);
    assert(mock.copy_buf_calls == copies_before + 2u);
    assert(mock.fill_buf_calls == fills_before + 1u);

    /* Small <4B range completely within a single unaligned span uses 1 copy and 0 fills. */
    copies_before = mock.copy_buf_calls;
    fills_before = mock.fill_buf_calls;
    gm_blit_record_fill_buffer_staged(&vkd, &cb, (VkCommandBuffer)42,
                                      (VkBuffer)0x5001, 1ull, 64ull, false, 2ull, 0xCCu,
                                      (VkBuffer)0x5002, 0ull);
    assert(mock.unaligned_fill_errors == 0u);
    assert(mock.copy_buf_calls == copies_before + 1u);
    assert(mock.fill_buf_calls == fills_before);
    gm_cb_state_destroy(&cb);

    /* 2. gm_sampler_acquire_ci deduplicates & properly refcounts constexpr samplers. */
    gm_sampler_mgr_t smgr;
    gm_sampler_mgr_init(&smgr, &vkd, 64u);
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxAnisotropy = 1.0f,
        .maxLod = 1000.0f,
    };
    VkSampler s1 = VK_NULL_HANDLE, s2 = VK_NULL_HANDLE;
    assert(gm_sampler_acquire_ci(&smgr, &sci, &s1) == VK_SUCCESS && s1 != VK_NULL_HANDLE);
    assert(gm_sampler_acquire_ci(&smgr, &sci, &s2) == VK_SUCCESS && s2 == s1);
    assert(smgr.actual_count == 1u);
    gm_sampler_release(&smgr, s1);
    assert(smgr.actual_count == 1u);
    gm_sampler_release(&smgr, s2);
    assert(smgr.actual_count == 0u);

    /* 3. Set-1 sampler triad variants (ClampToBorderColor=5, ClampToZero=4, integer, unnormalized). */
    gm_sampler_key_t k_border = {
        .min_filter = 1u, .mag_filter = 1u, .mip_filter = 2u,
        .s_addr = 5u, .t_addr = 5u, .r_addr = 0u,
        .border_color = 2u, .normalized_coords = 1u,
        .compare_func = 0u, .max_anisotropy = 4u,
        .lod_min_clamp = 0.0f, .lod_max_clamp = 3.4e38f,
    };
    VkSampler sb = VK_NULL_HANDLE;
    assert(gm_sampler_acquire(&smgr, &k_border, &sb) == VK_SUCCESS && sb != VK_NULL_HANDLE);
    assert(mock.last_sampler_ci.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER);
    assert(mock.last_sampler_ci.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER);
    assert(mock.last_sampler_ci.borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE);
    assert(mock.last_sampler_ci.anisotropyEnable == VK_TRUE);
    assert(mock.last_sampler_ci.maxLod == 1000.0f);
    gm_sampler_release(&smgr, sb);

    /* ClampToZero (4) preserves explicit opaque/custom borderColor rather than forcing transparent black. */
    gm_sampler_key_t k_zero = k_border;
    k_zero.s_addr = 4u;
    VkSampler sz = VK_NULL_HANDLE;
    assert(gm_sampler_acquire(&smgr, &k_zero, &sz) == VK_SUCCESS && sz != VK_NULL_HANDLE);
    assert(mock.last_sampler_ci.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER);
    assert(mock.last_sampler_ci.borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE);
    gm_sampler_release(&smgr, sz);

    /* Default TransparentBlack (0) still maps ClampToZero to FLOAT_TRANSPARENT_BLACK. */
    gm_sampler_key_t k_zero_def = k_zero;
    k_zero_def.border_color = 0u;
    VkSampler sz_def = VK_NULL_HANDLE;
    assert(gm_sampler_acquire(&smgr, &k_zero_def, &sz_def) == VK_SUCCESS && sz_def != VK_NULL_HANDLE);
    assert(mock.last_sampler_ci.borderColor == VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK);
    gm_sampler_release(&smgr, sz_def);

    /* Custom border color (borderColorSPI = 3) chains VkSamplerCustomBorderColorCreateInfoEXT. */
    gm_sampler_key_t k_custom = k_border;
    k_custom.border_color = 3u;
    k_custom.custom_border = 1u;
    k_custom.custom_border_color[0] = 0x3f800000u; /* 1.0f */
    k_custom.custom_border_color[1] = 0x3e800000u; /* 0.25f */
    k_custom.custom_border_color[2] = 0x3f000000u; /* 0.5f */
    k_custom.custom_border_color[3] = 0x3f800000u; /* 1.0f */
    VkSampler scust = VK_NULL_HANDLE;
    assert(gm_sampler_acquire(&smgr, &k_custom, &scust) == VK_SUCCESS && scust != VK_NULL_HANDLE);
    assert(mock.last_sampler_ci.borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT);
    assert(mock.last_sampler_has_custom_border);
    assert(mock.last_sampler_custom_border.format == VK_FORMAT_UNDEFINED);
    assert(mock.last_sampler_custom_border.customBorderColor.uint32[1] == 0x3e800000u);
    gm_sampler_release(&smgr, scust);

    /* Distinct custom colors do not alias in the sampler cache. */
    gm_sampler_key_t k_custom2 = k_custom;
    k_custom2.custom_border_color[1] = 0x3f400000u;
    VkSampler scust2 = VK_NULL_HANDLE;
    assert(gm_sampler_acquire(&smgr, &k_custom2, &scust2) == VK_SUCCESS && scust2 != scust);
    gm_sampler_release(&smgr, scust2);

    /* Integer variant forces NEAREST filter/mip, INT border color, normalized coords, no aniso/compare. */
    gm_sampler_key_t k_int = k_border;
    k_int.border_color = 1u;
    k_int.normalized_coords = 0u;
    k_int.is_compare_variant = 1u;
    k_int.is_integer_variant = 1u;
    VkSampler sint = VK_NULL_HANDLE;
    assert(gm_sampler_acquire(&smgr, &k_int, &sint) == VK_SUCCESS && sint != VK_NULL_HANDLE);
    assert(mock.last_sampler_ci.magFilter == VK_FILTER_NEAREST);
    assert(mock.last_sampler_ci.minFilter == VK_FILTER_NEAREST);
    assert(mock.last_sampler_ci.mipmapMode == VK_SAMPLER_MIPMAP_MODE_NEAREST);
    assert(mock.last_sampler_ci.borderColor == VK_BORDER_COLOR_INT_OPAQUE_BLACK);
    assert(mock.last_sampler_ci.anisotropyEnable == VK_FALSE);
    assert(mock.last_sampler_ci.compareEnable == VK_FALSE);
    assert(mock.last_sampler_ci.unnormalizedCoordinates == VK_FALSE);
    gm_sampler_release(&smgr, sint);

    /* Unnormalized float variant clamps minLod=maxLod=0 and disables anisotropy/compare. */
    gm_sampler_key_t k_unnorm = k_border;
    k_unnorm.normalized_coords = 0u;
    k_unnorm.is_compare_variant = 1u;
    VkSampler sun = VK_NULL_HANDLE;
    assert(gm_sampler_acquire(&smgr, &k_unnorm, &sun) == VK_SUCCESS && sun != VK_NULL_HANDLE);
    assert(mock.last_sampler_ci.unnormalizedCoordinates == VK_TRUE);
    assert(mock.last_sampler_ci.minLod == 0.0f && mock.last_sampler_ci.maxLod == 0.0f);
    assert(mock.last_sampler_ci.anisotropyEnable == VK_FALSE);
    assert(mock.last_sampler_ci.compareEnable == VK_FALSE);
    gm_sampler_release(&smgr, sun);

    /* 4. Unified GENERAL->GENERAL barrier covers color, depth/stencil, fragment, compute, and transfer. */
    gm_layout_barrier_t lb = gm_tex_layout_barrier(VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, true);
    assert((lb.src_stage & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) != 0u);
    assert((lb.src_stage & VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) != 0u);
    assert((lb.src_stage & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) != 0u);
    assert((lb.src_stage & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) != 0u);
    assert((lb.dst_stage & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) != 0u);
    assert((lb.dst_stage & VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT) != 0u);
    assert((lb.src_access & VK_ACCESS_MEMORY_WRITE_BIT) != 0u);
    assert((lb.dst_access & (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)) ==
           (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT));

    gm_sampler_mgr_destroy(&smgr);

    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_depth_stencil_access_queries(void) {
    gm_depth_stencil_state_t ds;

    /* Always + no write + no stencil -> neither reads nor writes depth/stencil. */
    gm_depth_stencil_build(7u /* MTLCompareFunctionAlways */, false, NULL, NULL, &ds);
    assert(!gm_depth_stencil_reads_depth(&ds));
    assert(!gm_depth_stencil_writes_depth(&ds));
    assert(!gm_depth_stencil_reads_stencil(&ds));
    assert(!gm_depth_stencil_writes_stencil(&ds));

    /* Never + no write -> does not read depth or write depth. */
    gm_depth_stencil_build(0u /* MTLCompareFunctionNever */, false, NULL, NULL, &ds);
    assert(!gm_depth_stencil_reads_depth(&ds));
    assert(!gm_depth_stencil_writes_depth(&ds));

    /* Less + write -> reads and writes depth. */
    gm_depth_stencil_build(1u /* MTLCompareFunctionLess */, true, NULL, NULL, &ds);
    assert(gm_depth_stencil_reads_depth(&ds));
    assert(gm_depth_stencil_writes_depth(&ds));

    /* Always + write -> writes depth without reading depth. */
    gm_depth_stencil_build(7u /* MTLCompareFunctionAlways */, true, NULL, NULL, &ds);
    assert(!gm_depth_stencil_reads_depth(&ds));
    assert(gm_depth_stencil_writes_depth(&ds));

    /* Stencil present with Always + KEEP ops -> no stencil read or write. */
    gm_stencil_desc_t nop_st = {
        .compare_fn = 7u, /* Always */
        .stencil_fail_op = 0u, /* Keep */
        .depth_fail_op = 0u,
        .depth_stencil_pass_op = 0u,
        .read_mask = 0xFFu,
        .write_mask = 0xFFu,
    };
    gm_depth_stencil_build(7u, false, &nop_st, NULL, &ds);
    assert(!gm_depth_stencil_reads_stencil(&ds));
    assert(!gm_depth_stencil_writes_stencil(&ds));

    /* Stencil compare Equal with non-zero read_mask -> reads stencil; write_mask=0 -> no write. */
    gm_stencil_desc_t cmp_st = nop_st;
    cmp_st.compare_fn = 2u; /* Equal */
    cmp_st.write_mask = 0u;
    gm_depth_stencil_build(7u, false, &cmp_st, NULL, &ds);
    assert(gm_depth_stencil_reads_stencil(&ds));
    assert(!gm_depth_stencil_writes_stencil(&ds));

    /* Stencil Always + REPLACE with write_mask != 0 -> writes stencil without reading existing. */
    gm_stencil_desc_t rep_st = nop_st;
    rep_st.depth_stencil_pass_op = 2u; /* Replace */
    gm_depth_stencil_build(7u, false, NULL, &rep_st, &ds);
    assert(!gm_depth_stencil_reads_stencil(&ds));
    assert(gm_depth_stencil_writes_stencil(&ds));

    /* Stencil Always + INCREMENT_CLAMP with write_mask != 0 -> both reads and writes stencil. */
    gm_stencil_desc_t inc_st = nop_st;
    inc_st.depth_stencil_pass_op = 3u; /* IncrementClamp */
    gm_depth_stencil_build(7u, false, NULL, &inc_st, &ds);
    assert(gm_depth_stencil_reads_stencil(&ds));
    assert(gm_depth_stencil_writes_stencil(&ds));

    /* NULL fails closed cleanly. */
    assert(!gm_depth_stencil_reads_depth(NULL));
    assert(!gm_depth_stencil_writes_depth(NULL));
    assert(!gm_depth_stencil_reads_stencil(NULL));
    assert(!gm_depth_stencil_writes_stencil(NULL));
}

typedef struct {
    _Atomic uint64_t *completed;
    uint64_t          poll_target;
    uint64_t          wait_target;
    uint32_t          poll_calls;
    uint32_t          wait_calls;
} mock_bindless_retry_ctx_t;

static void mock_bindless_poll(void *ctx) {
    mock_bindless_retry_ctx_t *rc = (mock_bindless_retry_ctx_t *)ctx;
    assert(gm_lock_tls()->depth == 0u);
    rc->poll_calls++;
    if (rc->poll_target > atomic_load(rc->completed)) {
        atomic_store(rc->completed, rc->poll_target);
    }
}

static bool mock_bindless_wait(void *ctx, uint64_t serial, uint64_t timeout_ns) {
    mock_bindless_retry_ctx_t *rc = (mock_bindless_retry_ctx_t *)ctx;
    assert(gm_lock_tls()->depth == 0u);
    assert(timeout_ns > 0ull);
    rc->wait_calls++;
    if (rc->wait_target >= serial) {
        atomic_store(rc->completed, serial);
        return true;
    }
    return false;
}

static void test_bindless_retry_lod_noop_and_slot0_fallback(void) {
    /* 1. Bindless slot exhaustion recovery: poll_fn first, then bounded serial drain,
     * and zero callback invocation when caller holds a ranked lock. */
    gm_bindless_heap_t h;
    assert(gm_bindless_heap_init(&h, 4u) == 0); /* usable slots: 1, 2, 3 */
    _Atomic uint64_t sub = 5ull;
    _Atomic uint64_t comp = 0ull;

    uint32_t s1 = gm_bindless_heap_alloc(&h, 0ull);
    uint32_t s2 = gm_bindless_heap_alloc(&h, 0ull);
    uint32_t s3 = gm_bindless_heap_alloc(&h, 0ull);
    assert(s1 >= 1u && s2 >= 1u && s3 >= 1u);
    gm_bindless_heap_retire(&h, s1, 5ull);
    gm_bindless_heap_retire(&h, s2, 5ull);
    gm_bindless_heap_retire(&h, s3, 5ull);

    /* Ranked lock held -> suppresses poll/wait callbacks and fails closed with 0. */
    mock_bindless_retry_ctx_t rc = { .completed = &comp, .poll_target = 5ull, .wait_target = 5ull };
    gm_mutex_t qmu;
    gm_mutex_init(&qmu, GM_LOCK_RANK_QUEUE, "test_qmu");
    gm_mutex_lock(&qmu);
    assert(gm_bindless_heap_alloc_with_retry(&h, &sub, &comp, mock_bindless_poll,
                                             mock_bindless_wait, &rc, UINT64_C(1000000000)) == 0u);
    gm_mutex_unlock(&qmu);
    gm_mutex_destroy(&qmu);
    assert(rc.poll_calls == 0u && rc.wait_calls == 0u);

    /* Unlocked: poll_fn advances completed_serial to 5 -> recovers slot without wait_fn. */
    uint32_t recovered_poll = gm_bindless_heap_alloc_with_retry(
        &h, &sub, &comp, mock_bindless_poll, mock_bindless_wait, &rc, UINT64_C(1000000000));
    assert(recovered_poll >= 1u && recovered_poll != UINT32_MAX);
    assert(rc.poll_calls == 1u && rc.wait_calls == 0u);

    /* Exhaust again behind serial 8 where poll_fn cannot advance -> wait_fn drains and recovers. */
    uint32_t s4 = gm_bindless_heap_alloc(&h, 5ull);
    uint32_t s5 = gm_bindless_heap_alloc(&h, 5ull);
    assert(s4 >= 1u && s5 >= 1u);
    atomic_store(&sub, 8ull);
    gm_bindless_heap_retire(&h, recovered_poll, 8ull);
    gm_bindless_heap_retire(&h, s4, 8ull);
    gm_bindless_heap_retire(&h, s5, 8ull);
    rc.poll_target = 5ull;
    rc.wait_target = 8ull;
    uint32_t recovered_wait = gm_bindless_heap_alloc_with_retry(
        &h, &sub, &comp, mock_bindless_poll, mock_bindless_wait, &rc, UINT64_C(1000000000));
    assert(recovered_wait >= 1u && recovered_wait != UINT32_MAX);
    assert(rc.wait_calls == 1u);
    assert(atomic_load(&comp) == 8ull);
    gm_bindless_heap_destroy(&h);

    /* 2. Sampler LOD-clamp no-op short-circuit avoids transient sampler/slot churn. */
    gm_sampler_key_t k = {
        .min_filter = 1u, .mag_filter = 1u, .mip_filter = 0u,
        .normalized_coords = 1u, .max_anisotropy = 1u,
        .lod_min_clamp = 0.0f, .lod_max_clamp = FLT_MAX,
    };
    /* Not mipmapped -> any valid LOD clamp is a no-op. */
    assert(gm_sampler_lod_clamp_is_noop(&k, 0.0f, 1000.0f));
    assert(gm_sampler_lod_clamp_is_noop(&k, 2.0f, 6.0f));
    /* Pixel coordinates (unnormalized) -> always a no-op even if mip_filter != 0. */
    k.mip_filter = 2u;
    k.normalized_coords = 0u;
    assert(gm_sampler_lod_clamp_is_noop(&k, 0.0f, 1000.0f));
    assert(gm_sampler_lod_clamp_is_noop(&k, 1.0f, 4.0f));
    /* Mipmapped normalized: clamped max (1000.0f) matches FLT_MAX; tighter clamps do NOT short-circuit. */
    k.normalized_coords = 1u;
    assert(gm_sampler_lod_clamp_is_noop(&k, 0.0f, 1000.0f));
    assert(gm_sampler_lod_clamp_is_noop(&k, 0.0f, FLT_MAX));
    assert(gm_sampler_lod_clamp_is_noop(&k, 0.0f, 5000.0f));
    assert(!gm_sampler_lod_clamp_is_noop(&k, 0.0f, 4.0f));
    assert(!gm_sampler_lod_clamp_is_noop(&k, 1.0f, 1000.0f));
    assert(!gm_sampler_lod_clamp_is_noop(&k, -1.0f, 1.0f));
    assert(!gm_sampler_lod_clamp_is_noop(&k, 5.0f, 2.0f));
    assert(!gm_sampler_lod_clamp_is_noop(&k, NAN, 1.0f));

    /* 3. Set-1 slot 0 safe fallback sampler descriptor contract. */
    VkSamplerCreateInfo fb = gm_sampler_fallback_ci();
    assert(fb.sType == VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    assert(fb.magFilter == VK_FILTER_NEAREST && fb.minFilter == VK_FILTER_NEAREST);
    assert(fb.mipmapMode == VK_SAMPLER_MIPMAP_MODE_NEAREST);
    assert(fb.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    assert(fb.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    assert(fb.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    assert(fb.unnormalizedCoordinates == VK_FALSE);
    assert(fb.minLod == 0.0f && fb.maxLod == 0.0f);
}

static void test_storage_buf_rebase_and_null_pointer_guard(void) {
    /* 1. Unaligned storage-buffer offset rebasing (e.g. Photoshop compute byte/4B offsets). */
    gm_storage_buf_rebase_t r;
    /* Aligned offset -> zero bias. */
    assert(gm_storage_buf_rebase(256ull, 64ull, 1024ull, 16ull, 0ull, &r));
    assert(!r.use_null_page && !r.needs_staging &&
           r.desc_vk_offset == 320ull && r.bias_bytes == 0u && r.desc_range == 960ull);

    /* Unaligned 4-byte offset under 16-byte minStorageBufferOffsetAlignment -> rebase down + 4B bias. */
    assert(gm_storage_buf_rebase(256ull, 20ull, 1024ull, 16ull, 0ull, &r));
    assert(!r.use_null_page && !r.needs_staging &&
           r.desc_vk_offset == 272ull && r.bias_bytes == 4u && r.desc_range == 1008ull);

    /* Unaligned odd byte offset under 64-byte alignment -> rebase down + 37B bias, clamped by maxRange. */
    assert(gm_storage_buf_rebase(1024ull, 37ull, 4096ull, 64ull, 2048ull, &r));
    assert(!r.use_null_page && !r.needs_staging &&
           r.desc_vk_offset == 1024ull && r.bias_bytes == 37u && r.desc_range == 2048ull);

    /* Sub-page host-imported vk_base unaligned to min_align backs up to page-aligned 0 with exact bias
     * (never dropped to null page; needs_staging is informational only for sub-page imports). */
    assert(gm_storage_buf_rebase(16ull, 4ull, 1024ull, 64ull, 0ull, &r));
    assert(!r.use_null_page && r.needs_staging && r.desc_vk_offset == 0ull && r.bias_bytes == 20u &&
           r.desc_range == 1040ull);
    assert(gm_storage_buf_rebase(12ull, 0ull, 256ull, 16ull, 0ull, &r));
    assert(!r.use_null_page && r.needs_staging && r.desc_vk_offset == 0ull && r.bias_bytes == 12u &&
           r.desc_range == 268ull);

    /* Device limits below 16 bytes (e.g. RADV minStorageBufferOffsetAlignment=4) clamp up to 16 bytes
     * to preserve ABI v4 Set-0 residual parity with rdna4x_v4_compute_set0_buf_window. */
    assert(gm_storage_buf_rebase(0ull, 8ull, 256ull, 4ull, 0ull, &r));
    assert(!r.use_null_page && !r.needs_staging && r.desc_vk_offset == 0ull && r.bias_bytes == 8u &&
           r.desc_range == 256ull);
    assert(gm_storage_buf_rebase(12ull, 0ull, 256ull, 4ull, 0ull, &r));
    assert(!r.use_null_page && r.needs_staging && r.desc_vk_offset == 0ull && r.bias_bytes == 12u &&
           r.desc_range == 268ull);
    assert(gm_storage_buf_rebase(0ull, 20ull, 256ull, 24ull, 0ull, &r));
    assert(!r.use_null_page && !r.needs_staging && r.desc_vk_offset == 0ull && r.bias_bytes == 20u &&
           r.desc_range == 256ull);

    /* Empty buffer or bind_offset >= buf_len routes cleanly to null-page dummy buffer. */
    assert(gm_storage_buf_rebase(0ull, 0ull, 0ull, 16ull, 0ull, &r) && r.use_null_page && r.bias_bytes == 0u);
    assert(gm_storage_buf_rebase(256ull, 1024ull, 1024ull, 16ull, 0ull, &r) && r.use_null_page);
    assert(gm_storage_buf_rebase(256ull, 2048ull, 1024ull, 16ull, 0ull, &r) && r.use_null_page);

    /* Overflow rejected fail-closed. */
    assert(!gm_storage_buf_rebase(UINT64_MAX - 8ull, 16ull, 64ull, 16ull, 0ull, &r));

    /* 2. Shader null-pointer read guard in gm_pack_v4_stage_inputs & gm_resolve_safe_buf_binding. */
    const uint64_t kZeroPage = 0x700000000ull;
    gm_stage_slots_t st;
    memset(&st, 0, sizeof(st));
    st.buf_mask = (1u << 0) | (1u << 1) | (1u << 2);
    /* Slot 0: valid buffer */
    st.bufs[0] = (gm_buf_slot_t){ .gpu_va = 0x800000000ull, .offset = 24ull, .length = 256ull };
    /* Slot 1: null/zero GPU VA -> must redirect to zero_addr with zero offset/residual */
    st.bufs[1] = (gm_buf_slot_t){ .gpu_va = 0ull, .offset = 128ull, .length = 512ull };
    /* Slot 2: out-of-range offset >= length -> must redirect to zero_addr to prevent UTCL2 fault */
    st.bufs[2] = (gm_buf_slot_t){ .gpu_va = 0x900000000ull, .offset = 256ull, .length = 256ull };

    rdna4x_v4_stage_inputs_t v4in;
    gm_pack_v4_stage_inputs(&st, kZeroPage, 0x2000ull, 0x3000ull, &v4in);
    assert(v4in.buf_gpu_addr[0] == 0x800000000ull && v4in.buf_bind_offset[0] == 24ull &&
           v4in.buf_length[0] == 256ull && v4in.buf_desc_residual[0] == 24u);
    assert(v4in.buf_gpu_addr[1] == kZeroPage && v4in.buf_bind_offset[1] == 0ull &&
           v4in.buf_length[1] == 0ull && v4in.buf_desc_residual[1] == 0u);
    assert(v4in.buf_gpu_addr[2] == kZeroPage && v4in.buf_bind_offset[2] == 0ull &&
           v4in.buf_length[2] == 0ull && v4in.buf_desc_residual[2] == 0u);
}

static void test_render_pass_fail_disarm_and_image_view_guard(void) {
    /* 1. Texture image-view creation must fail closed unless rc==VK_SUCCESS and view!=NULL. */
    assert(!gm_render_image_view_ready(VK_ERROR_OUT_OF_DEVICE_MEMORY, (VkImageView)0x10));
    assert(!gm_render_image_view_ready(VK_ERROR_DEVICE_LOST, (VkImageView)0x10));
    assert(!gm_render_image_view_ready(VK_SUCCESS, VK_NULL_HANDLE));
    assert(gm_render_image_view_ready(VK_SUCCESS, (VkImageView)0x10));

    /* 2. Programmable sample-position validation. */
    assert(gm_render_validate_sample_positions(false, 0u, 1u, 0u));
    assert(!gm_render_validate_sample_positions(false, 0x0Fu, 4u, 4u));
    assert(!gm_render_validate_sample_positions(true, 0x0Fu, 4u, 2u));
    assert(!gm_render_validate_sample_positions(true, 0x1Fu, 16u, 16u));
    assert(!gm_render_validate_sample_positions(true, 0x03u, 4u, 4u));
    assert(gm_render_validate_sample_positions(true, 0x0Fu, 4u, 4u));

    /* 3. Render-pass validation failure marks CB error and disarms Vulkan recording
     *    so the encoder stays non-nil without emitting commands to a null/invalid pass. */
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);
    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_cb_state_t cb;
    gm_cb_state_init(&cb, 99u, (VkCommandBuffer)0x55);
    bool drop_writes = false;
    VkCommandBuffer cmd = (VkCommandBuffer)0x55;
    assert(gm_render_should_emit_commands(false, drop_writes, cmd));
    assert(gm_render_should_emit_clear_only_pass(false, false, true, false, cmd));
    assert(!gm_render_should_emit_clear_only_pass(true, false, true, false, cmd));
    assert(!gm_render_should_emit_clear_only_pass(false, true, true, false, cmd));
    assert(!gm_render_should_emit_clear_only_pass(false, false, false, false, cmd));
    assert(!gm_render_should_emit_clear_only_pass(false, false, true, false, VK_NULL_HANDLE));

    assert(gm_render_pass_begin_fail(&cb, 43, &drop_writes, &cmd));
    assert(cb.status == GM_CB_STATUS_ERROR);
    assert(cb.error_code == 43);
    assert(drop_writes);
    assert(cmd == VK_NULL_HANDLE);
    assert(!gm_render_should_emit_commands(false, drop_writes, cmd));
    assert(!gm_render_should_emit_commands(true, false, (VkCommandBuffer)0x55));
    assert(!gm_render_should_emit_clear_only_pass(false, false, true, drop_writes, (VkCommandBuffer)0x55));
    assert(!gm_render_should_emit_clear_only_pass(false, false, true, drop_writes, cmd));

    gm_draw_cache_t dc;
    gm_draw_cache_reset(&dc);
    gm_stage_slots_t slots;
    memset(&slots, 0, sizeof(slots));
    const uint32_t draws_before = mock.draw_calls;
    const uint32_t binds_before = mock.bind_pipe_calls;
    assert(!gm_render_record_draw(&vkd, &cb, &dc, &slots, &slots,
                                  0u, 0u, (VkPipeline)0x90, cmd, 3u, 1u, 0u, 0u));
    assert(mock.draw_calls == draws_before);
    assert(mock.bind_pipe_calls == binds_before);

    gm_vk_device_close(&vkd);
}

static void test_sampler_border_clamp_and_unspecialized_write_mask(void) {
    /* Standard Metal border colors 0..2 pass through; SPI customBorderColor (3) clamps to 0. */
    assert(gm_sampler_v4_border_color(0u) == 0u);
    assert(gm_sampler_v4_border_color(1u) == 1u);
    assert(gm_sampler_v4_border_color(2u) == 2u);
    assert(gm_sampler_v4_border_color(3u) == 0u);
    assert(gm_sampler_v4_border_color(99u) == 0u);

    /* Metal 4 MTLColorWriteMaskUnspecialized (0x10) maps to all active attachment channels. */
    assert(gm_intfmt_write_mask(0x10u, 4u) ==
           (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT));
    assert(gm_intfmt_write_mask(0x10u, 2u) ==
           (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT));
    assert(gm_intfmt_write_mask(0u, 4u) == 0u);
}

static void test_bindless_encode_gate_prevents_premature_reuse_and_reaps_abandoned(void) {
    _Atomic uint64_t submitted = 5ull;
    _Atomic uint32_t active_enc = 0u;
    _Atomic uint64_t abandoned_wm = 0ull;

    gm_bindless_heap_t h;
    assert(gm_bindless_heap_init(&h, 2u) == 0); /* 1 usable slot: slot 1 */
    gm_bindless_heap_set_encode_gate(&h, &submitted, &active_enc, &abandoned_wm);

    uint32_t s = gm_bindless_heap_alloc(&h, 5ull);
    assert(s == 1u);

    /* Uncommitted CB starts encoding while submitted == completed == 5. */
    atomic_fetch_add(&active_enc, 1u);
    uint64_t rser = atomic_load(&submitted) + (uint64_t)atomic_load(&active_enc);
    assert(rser == 6ull);
    gm_bindless_heap_retire(&h, s, rser);

    /* Slot 1 MUST NOT be reallocated while the uncommitted CB is still encoding. */
    assert(gm_bindless_heap_alloc(&h, 5ull) == 0u);
    assert(gm_bindless_heap_reap(&h, 5ull) == 0u);

    /* Abandoning the uncommitted CB raises watermark and drops active_enc -> reaps cleanly. */
    atomic_store(&abandoned_wm, 6ull);
    atomic_store(&active_enc, 0u);
    assert(gm_bindless_heap_reap(&h, 5ull) == 1u);
    assert(gm_bindless_heap_alloc(&h, 5ull) == 1u);

    gm_bindless_heap_destroy(&h);
}

int main(void) {
    test_bindless_fence_gated_recycling();
    test_draw_cache_backing_gen_and_continuation();
    test_readonly_nocopy_rejection_and_m4_features();
    test_residency_o1_buffer_only_fast_path();
    test_v021_unaligned_fill_and_constexpr_sampler_mgr();
    test_depth_stencil_access_queries();
    test_bindless_retry_lod_noop_and_slot0_fallback();
    test_storage_buf_rebase_and_null_pointer_guard();
    test_render_pass_fail_disarm_and_image_view_guard();
    test_sampler_border_clamp_and_unspecialized_write_mask();
    test_bindless_encode_gate_prevents_premature_reuse_and_reaps_abandoned();
    printf("PASS test-core-binding-encode\n");
    return 0;
}
