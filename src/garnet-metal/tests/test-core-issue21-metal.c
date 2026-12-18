/*
 * test-core-issue21-metal.c - Offline ASan+UBSan unit tests for Issue #21 Metal fixes:
 *   1. Locked IOSurface standin plane offset & import bounds validation
 *   2. Shared-VRAM IOAccel VkImageFormatListCreateInfo DCC plan for mutable sRGB pairs
 *   3. Host-cached GTT-only writeback staging (no silent WC BAR0 VRAM spill)
 *   4. Read-only Managed NoCopy Full-BAR VRAM OOM-only spill
 *   5. Standin writeback generation coalescing & sync-publish guarantees
 *   6. WC streaming row copy (gm_plane_copy_rows_wc) alignment & stride fidelity
 *   7. First-8 + power-of-two rate-limited diagnostic predicate
 */
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/gm_common.h"
#include "core/gm_memory_pool.h"
#include "core/gm_surface_display.h"
#include "core/gm_texture_format.h"
#include "mock_vk_device.h"

static void test_locked_standin_import_bounds(void) {
    size_t off = 999u;

    /* NULL surface or plane base must fail closed. */
    assert(!gm_ios_standin_locked_import_ok(0u, 0x100000u, 4096ull, 4096u, &off));
    assert(off == 0u);
    assert(!gm_ios_standin_locked_import_ok(0x100000u, 0u, 4096ull, 4096u, &off));

    /* Plane base below surface base must fail closed. */
    assert(!gm_ios_standin_locked_import_ok(0x100000u, 0x0ff000u, 4096ull, 8192u, &off));

    /* Unaligned surface base (non-4KiB) fails closed. */
    assert(!gm_ios_standin_locked_import_ok(0x100010u, 0x100010u, 4096ull, 8192u, &off));

    /* Valid single-plane locked surface base (even if unlocked base was NULL before lock). */
    assert(gm_ios_standin_locked_import_ok(0x200000u, 0x200000u, 1920ull * 1080ull * 4ull,
                                           1920u * 1080u * 4u, &off));
    assert(off == 0u);

    /* Valid multi-plane (e.g. NV12 chroma plane at 4B-aligned offset inside alloc_size). */
    const size_t y_size = 1920u * 1080u;
    const size_t uv_size = 1920u * 540u;
    assert(gm_ios_standin_locked_import_ok(0x300000u, 0x300000u + y_size, uv_size,
                                           y_size + uv_size, &off));
    assert(off == y_size);

    /* Unaligned plane offset (not 4B-aligned) fails closed. */
    assert(!gm_ios_standin_locked_import_ok(0x300000u, 0x300002u, 4096ull, 8192u, &off));

    /* Stage bytes exceeding remaining alloc_size fails closed. */
    assert(!gm_ios_standin_locked_import_ok(0x300000u, 0x301000u, 8192ull, 8192u, &off));
}

static void test_ioaccel_format_list_dcc_plan(void) {
    /* BGRA8Unorm / BGRA8Unorm_sRGB with MUTABLE_FORMAT_BIT -> attach 2-format list, DCC ok. */
    gm_ioaccel_format_list_plan_t p = gm_ioaccel_format_list_plan(
        VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB,
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    assert(p.attach_format_list);
    assert(p.format_count == 2u);
    assert(p.formats[0] == VK_FORMAT_B8G8R8A8_UNORM);
    assert(p.formats[1] == VK_FORMAT_B8G8R8A8_SRGB);
    assert(p.dcc_pair_compatible);

    /* RGBA8Unorm / RGBA8Unorm_sRGB reverse direction -> attach 2-format list, DCC ok. */
    p = gm_ioaccel_format_list_plan(
        VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    assert(p.attach_format_list);
    assert(p.format_count == 2u);
    assert(p.formats[0] == VK_FORMAT_R8G8B8A8_SRGB);
    assert(p.formats[1] == VK_FORMAT_R8G8B8A8_UNORM);
    assert(p.dcc_pair_compatible);

    /* STORAGE_BIT disables DCC even on sRGB pair, while still building format list. */
    p = gm_ioaccel_format_list_plan(
        VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB,
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    assert(p.attach_format_list);
    assert(p.format_count == 2u);
    assert(!p.dcc_pair_compatible);

    /* Mutable format without an sRGB partner (e.g. RGBA16F) -> no format list, DCC incompatible. */
    p = gm_ioaccel_format_list_plan(
        VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED,
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    assert(!p.attach_format_list);
    assert(p.format_count == 0u);
    assert(!p.dcc_pair_compatible);

    /* Non-mutable format without STORAGE_BIT -> no format list needed, DCC compatible. */
    p = gm_ioaccel_format_list_plan(
        VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED,
        0u,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    assert(!p.attach_format_list);
    assert(p.format_count == 0u);
    assert(p.dcc_pair_compatible);

    /* Non-mutable format with STORAGE_BIT -> DCC incompatible. */
    p = gm_ioaccel_format_list_plan(
        VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB,
        0u,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    assert(!p.attach_format_list);
    assert(!p.dcc_pair_compatible);
}

static void test_gtt_only_and_managed_ro_spill(void) {
    /* 1. Mode selection pure policy. */
    assert(gm_buffer_select_shared_vram_mode(GM_SHARED_VRAM_AUTO, GM_STORAGE_SHARED,
                                             true, true, false) == GM_SHARED_VRAM_GTT_ONLY);
    assert(gm_buffer_select_shared_vram_mode(GM_SHARED_VRAM_FORCE_ON, GM_STORAGE_SHARED,
                                             false, true, false) == GM_SHARED_VRAM_GTT_ONLY);
    assert(gm_buffer_select_shared_vram_mode(GM_SHARED_VRAM_FORCE_OFF, GM_STORAGE_SHARED,
                                             true, true, false) == GM_SHARED_VRAM_GTT_ONLY);

    assert(gm_buffer_select_shared_vram_mode(GM_SHARED_VRAM_AUTO, GM_STORAGE_SHARED,
                                             true, false, false) == GM_SHARED_VRAM_GTT_PREFER_FALLBACK);
    assert(gm_buffer_select_shared_vram_mode(GM_SHARED_VRAM_FORCE_OFF, GM_STORAGE_SHARED,
                                             true, false, false) == GM_SHARED_VRAM_FORCE_OFF);

    /* Read-only Managed NoCopy fallback -> OOM-only Full-BAR spill unless FORCE_OFF. */
    assert(gm_buffer_select_shared_vram_mode(GM_SHARED_VRAM_AUTO, GM_STORAGE_MANAGED,
                                             false, false, true) == GM_SHARED_VRAM_GTT_PREFER_FALLBACK);
    assert(gm_buffer_select_shared_vram_mode(GM_SHARED_VRAM_FORCE_OFF, GM_STORAGE_MANAGED,
                                             false, false, true) == GM_SHARED_VRAM_FORCE_OFF);
    /* Regular Managed (non-NoCopy-RO) keeps device mode (which does not spill in plan). */
    assert(gm_buffer_select_shared_vram_mode(GM_SHARED_VRAM_AUTO, GM_STORAGE_MANAGED,
                                             false, false, false) == GM_SHARED_VRAM_AUTO);

    /* 2. Live mock-Vulkan pool verification. */
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.bar.full_bar);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 0ull);

    const uint64_t sz = 4ull << 20;

    /* (a) GM_SHARED_VRAM_GTT_ONLY allocates HOST_CACHED GTT and NEVER spills to BAR0 VRAM. */
    gm_shared_buf_plan_t gtt_only_plan = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_SHARED, sz, GM_SHARED_VRAM_GTT_ONLY);
    assert(gtt_only_plan.fallback_gtt_mem_type >= 0);
    assert(gtt_only_plan.vram_host_mem_type == -1);
    assert(!gtt_only_plan.allow_oom_fallback);
    assert(gtt_only_plan.strategy != GM_BUF_PLACE_VRAM_HOST_FIRST);

    gm_mem_alloc_t a_gtt;
    bool fb = false;
    assert(gm_memory_pool_alloc_shared_buffer_mode(
        &pool, UINT32_MAX, false, GM_STORAGE_SHARED, sz, 256ull,
        GM_SHARED_VRAM_GTT_ONLY, false, &a_gtt, &fb) == VK_SUCCESS);
    assert(!a_gtt.is_device_local && !fb);
    assert((dev.mem_props.memoryTypes[a_gtt.mem_type].propertyFlags &
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0u);
    gm_memory_pool_free(&pool, &a_gtt, 0ull);
    gm_memory_pool_reap(&pool, 0ull, mv.mock_clock_ns + GM_POOL_IDLE_RELEASE_NS + 1ull);

    /* Under injected GTT OOM, GM_SHARED_VRAM_GTT_ONLY fails cleanly instead of silent BAR0 spill. */
    mv.inject_oom_countdown = 1;
    gm_mem_alloc_t a_oom;
    fb = false;
    assert(gm_memory_pool_alloc_shared_buffer_mode(
        &pool, UINT32_MAX, false, GM_STORAGE_SHARED, sz, 256ull,
        GM_SHARED_VRAM_GTT_ONLY, false, &a_oom, &fb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(!fb);

    /* If memoryTypeBits only exposes DEVICE_LOCAL BAR0, GM_SHARED_VRAM_GTT_ONLY still refuses it. */
    uint32_t bar0_only_bits = 0u;
    for (uint32_t i = 0u; i < dev.mem_props.memoryTypeCount; ++i) {
        VkMemoryPropertyFlags pf = dev.mem_props.memoryTypes[i].propertyFlags;
        if ((pf & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) ==
            (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            bar0_only_bits |= (1u << i);
        }
    }
    assert(bar0_only_bits != 0u);
    gm_shared_buf_plan_t no_gtt_plan = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, bar0_only_bits, false, GM_STORAGE_SHARED, sz, GM_SHARED_VRAM_GTT_ONLY);
    assert(no_gtt_plan.fallback_gtt_mem_type == -1);
    assert(no_gtt_plan.vram_host_mem_type == -1);

    /* (b) Read-only Managed NoCopy fallback (GM_STORAGE_MANAGED + GTT_PREFER_FALLBACK):
     * uses GTT first, spills to Full-BAR VRAM ONLY on GTT OOM, respects FORCE_OFF and Small-BAR. */
    gm_shared_buf_plan_t m_plan = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_MANAGED, sz, GM_SHARED_VRAM_GTT_PREFER_FALLBACK);
    assert(m_plan.strategy != GM_BUF_PLACE_VRAM_HOST_FIRST);
    assert(m_plan.fallback_gtt_mem_type >= 0);
    assert(m_plan.vram_host_mem_type >= 0);
    assert(m_plan.allow_oom_fallback);

    /* Normal GTT allocation succeeds without touching VRAM. */
    gm_mem_alloc_t m_gtt;
    fb = false;
    assert(gm_memory_pool_alloc_shared_buffer_mode(
        &pool, UINT32_MAX, false, GM_STORAGE_MANAGED, sz, 256ull,
        GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &m_gtt, &fb) == VK_SUCCESS);
    assert(!m_gtt.is_device_local && !fb);
    gm_memory_pool_free(&pool, &m_gtt, 0ull);
    gm_memory_pool_reap(&pool, 0ull, mv.mock_clock_ns + 2ull * (GM_POOL_IDLE_RELEASE_NS + 1ull));

    /* Injected GTT OOM -> read-only Managed NoCopy fallback spills to Full-BAR BAR0 VRAM. */
    mv.inject_oom_countdown = 1;
    gm_mem_alloc_t m_spill;
    fb = false;
    assert(gm_memory_pool_alloc_shared_buffer_mode(
        &pool, UINT32_MAX, false, GM_STORAGE_MANAGED, sz, 256ull,
        GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &m_spill, &fb) == VK_SUCCESS);
    assert(m_spill.is_device_local && fb && m_spill.mapped != NULL);
    gm_memory_pool_free(&pool, &m_spill, 0ull);
    gm_memory_pool_reap(&pool, 0ull, mv.mock_clock_ns + 3ull * (GM_POOL_IDLE_RELEASE_NS + 1ull));

    /* GARNET_SHARED_VRAM=0 (FORCE_OFF) blocks Managed spill. */
    dev.bar.shared_vram_mode = GM_SHARED_VRAM_FORCE_OFF;
    mv.inject_oom_countdown = 1;
    assert(gm_memory_pool_alloc_shared_buffer_mode(
        &pool, UINT32_MAX, false, GM_STORAGE_MANAGED, sz, 256ull,
        GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_oom, &fb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    dev.bar.shared_vram_mode = GM_SHARED_VRAM_AUTO;

    /* Small-BAR blocks Managed spill. */
    dev.bar.full_bar = false;
    mv.inject_oom_countdown = 1;
    assert(gm_memory_pool_alloc_shared_buffer_mode(
        &pool, UINT32_MAX, false, GM_STORAGE_MANAGED, sz, 256ull,
        GM_SHARED_VRAM_GTT_PREFER_FALLBACK, false, &a_oom, &fb) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    dev.bar.full_bar = true;

    /* Non-fallback GM_STORAGE_MANAGED with AUTO/FORCE_ON stays GTT-only (never VRAM-first). */
    gm_shared_buf_plan_t m_auto = gm_buffer_plan_shared_placement_mode(
        &dev, 0ull, UINT32_MAX, false, GM_STORAGE_MANAGED, sz, GM_SHARED_VRAM_AUTO);
    assert(m_auto.vram_host_mem_type == -1 && !m_auto.allow_oom_fallback);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_writeback_coalescing(void) {
    /* Latest generation MUST always publish (including synchronous waitUntilCompleted before next CB). */
    assert(!gm_ios_writeback_should_skip_publish(1ull, 1ull, false));
    assert(!gm_ios_writeback_should_skip_publish(42ull, 42ull, false));

    /* Superseded async writeback (entry_gen < latest_gen, no sync waiter) skips obsolete CPU copy. */
    assert(gm_ios_writeback_should_skip_publish(1ull, 2ull, false));
    assert(gm_ios_writeback_should_skip_publish(3ull, 10ull, false));

    /* Synchronous mid-frame read / event signal / drawable present / waitUntilCompleted MUST publish. */
    assert(!gm_ios_writeback_should_skip_publish(1ull, 2ull, true));
    assert(!gm_ios_writeback_should_skip_publish(3ull, 10ull, true));

    /* Untracked direct publish (entry_gen == 0) MUST always publish. */
    assert(!gm_ios_writeback_should_skip_publish(0ull, 5ull, false));
    assert(!gm_ios_writeback_should_skip_publish(0ull, 0ull, false));
}

static void test_wc_row_copy_fidelity(void) {
    const size_t widths[] = { 1u, 7u, 15u, 16u, 17u, 31u, 63u, 64u, 65u, 131u, 256u };
    const size_t offsets[] = { 0u, 1u, 3u, 8u, 15u, 16u };
    uint8_t src_buf[4096];
    uint8_t dst_buf[4096];
    uint8_t ref_buf[4096];

    for (size_t i = 0u; i < sizeof(src_buf); ++i) {
        src_buf[i] = (uint8_t)((i * 73u + 19u) & 0xffu);
    }

    /* Zero-size no-ops must not touch memory. */
    gm_plane_copy_rows_wc(NULL, src_buf, 16u, 16u, 1u);
    gm_plane_copy_rows_wc(dst_buf, NULL, 16u, 16u, 1u);
    gm_plane_copy_rows_wc(dst_buf, src_buf, 0u, 16u, 4u);
    gm_plane_copy_rows_wc(dst_buf, src_buf, 16u, 16u, 0u);

    for (size_t wi = 0u; wi < sizeof(widths) / sizeof(widths[0]); ++wi) {
        const size_t w = widths[wi];
        const size_t pitches[2] = { w, w + 29u };
        for (size_t pi = 0u; pi < 2u; ++pi) {
            const size_t pitch = pitches[pi];
            const size_t rows = 5u;
            for (size_t oi = 0u; oi < sizeof(offsets) / sizeof(offsets[0]); ++oi) {
                const size_t off = offsets[oi];
                memset(dst_buf, 0xCC, sizeof(dst_buf));
                memset(ref_buf, 0xCC, sizeof(ref_buf));
                gm_plane_copy_rows(ref_buf + off, src_buf + off, w, pitch, rows);
                gm_plane_copy_rows_wc(dst_buf + off, src_buf + off, w, pitch, rows);
                assert(memcmp(dst_buf, ref_buf, sizeof(dst_buf)) == 0);
            }
        }
    }
}

static void test_diag_rate_limit_predicate(void) {
    _Atomic uint64_t cnt = 0ull;
    for (uint64_t i = 1ull; i <= 512ull; ++i) {
        uint64_t out = 0ull;
        const bool hit = gm_diag_rate_limit_hit(&cnt, &out);
        assert(out == i);
        const bool expect = (i <= 8ull) || ((i & (i - 1ull)) == 0ull);
        assert(hit == expect);
    }
}

int main(void) {
    test_locked_standin_import_bounds();
    test_ioaccel_format_list_dcc_plan();
    test_gtt_only_and_managed_ro_spill();
    test_writeback_coalescing();
    test_wc_row_copy_fidelity();
    test_diag_rate_limit_predicate();
    printf("test-core-issue21-metal: ALL PASSED\n");
    return 0;
}
