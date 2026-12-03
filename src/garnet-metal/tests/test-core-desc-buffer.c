/*
 * test-core-desc-buffer.c - ASan+UBSan host unit tests for gm_desc_buffer.{h,c}:
 * VK_EXT_descriptor_buffer GPU-VA ring allocator, vkGetDescriptorEXT direct writes,
 * alignment enforcement, wraparound protection against overwriting live GPU frames,
 * automatic fallback to legacy Set-0/Set-1 on kill-switch / missing ext / OOM / ring full.
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_desc_buffer.h"

static void test_desc_buffer_alloc_write_and_bind(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(gm_db_is_enabled(&dev));

    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
    assert(mgr.mode == GM_DB_MODE_DESCRIPTOR_BUFFER);
    assert(mgr.res_ring.capacity == 4096u);
    assert(mgr.smp_ring.capacity == 1024u);
    assert(mgr.res_ring.offset_alignment == 64u);
    assert(gm_db_descriptor_size(&mgr, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) == 16u);
    assert(gm_db_descriptor_size(&mgr, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) == 32u);
    assert(gm_db_descriptor_size(&mgr, VK_DESCRIPTOR_TYPE_SAMPLER) == 16u);

    /* Unaligned size request (80 bytes) aligns up to 128 bytes (2 * 64). */
    gm_db_slice_t rslice, sslice;
    assert(gm_db_alloc_resource_slice(&mgr, 80u, &rslice));
    assert(rslice.offset == 0u && rslice.size == 128u);
    assert((rslice.offset % 64u) == 0u);
    assert(rslice.gpu_va == mgr.res_ring.gpu_va);

    assert(gm_db_alloc_sampler_slice(&mgr, 16u, &sslice));
    assert(sslice.offset == 0u && sslice.size == 64u);
    assert(sslice.is_sampler);

    /* Direct raw descriptor writes via vkGetDescriptorEXT straight into mapped memory. */
    const VkDeviceAddress buf_va = UINT64_C(0x200001000);
    assert(gm_db_write_buffer_desc(&mgr, &rslice, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   buf_va, 4096u, VK_FORMAT_UNDEFINED));
    assert(gm_db_write_image_desc(&mgr, &rslice, 32u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                  (VkImageView)(uintptr_t)0x7777u,
                                  VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE));
    assert(gm_db_write_sampler_desc(&mgr, &sslice, 0u, (VkSampler)(uintptr_t)0x8888u));
    assert(mv.get_desc_calls == 3u);

    /* Verify raw descriptor payload landed directly in mapped ring memory. */
    assert(rslice.cpu_ptr[0] == (uint8_t)VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    assert(rslice.cpu_ptr[1] == 0xD8u);
    VkDeviceAddress stored_va = 0u;
    memcpy(&stored_va, rslice.cpu_ptr + 4u, 8u);
    assert(stored_va == buf_va);
    assert(rslice.cpu_ptr[32] == (uint8_t)VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    assert(sslice.cpu_ptr[0] == (uint8_t)VK_DESCRIPTOR_TYPE_SAMPLER);

    /* Bounds checks and ring-type safety checks. */
    assert(!gm_db_write_buffer_desc(&mgr, &rslice, 120u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                    buf_va, 4096u, VK_FORMAT_UNDEFINED)); /* OOB: 120+16 > 128 */
    assert(!gm_db_write_buffer_desc(&mgr, &sslice, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                    buf_va, 4096u, VK_FORMAT_UNDEFINED)); /* wrong ring */
    assert(!gm_db_write_sampler_desc(&mgr, &rslice, 0u, (VkSampler)(uintptr_t)0x8888u)); /* wrong ring */

    /* Bind rings & set descriptor buffer offsets. */
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC400u;
    VkPipelineLayout layout = (VkPipelineLayout)(uintptr_t)0x5100u;
    assert(gm_db_cmd_bind_rings(&mgr, cmd));
    assert(mv.bind_desc_buf_calls == 1u);
    assert(mv.last_desc_buf_addrs[0] == mgr.res_ring.gpu_va);
    assert(mv.last_desc_buf_addrs[1] == mgr.smp_ring.gpu_va);

    const uint32_t indices[2] = { 0u, 1u };
    const VkDeviceSize offsets[2] = { rslice.offset, sslice.offset };
    assert(gm_db_cmd_set_offsets(&mgr, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 layout, 0u, 2u, indices, offsets));
    assert(mv.set_desc_offset_calls == 1u && mv.last_desc_set_count == 2u);

    /* Reject unaligned or out-of-range offsets. */
    const VkDeviceSize bad_offsets[2] = { 16u, 0u };
    assert(!gm_db_cmd_set_offsets(&mgr, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                  layout, 0u, 2u, indices, bad_offsets));

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_ring_wraparound_protection_and_stress(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* Small 512-byte resource ring (8 x 64-byte aligned slots) to test exact wraparound. */
    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 512u, 256u) == VK_SUCCESS);
    assert(mgr.res_ring.capacity == 512u);

    /* Frame 1 consumes 384 bytes [0..384). */
    gm_db_slice_t s1;
    assert(gm_db_alloc_resource_slice(&mgr, 384u, &s1));
    assert(s1.offset == 0u && s1.size == 384u);
    assert(gm_db_select_draw_path(&mgr, true) == GM_DB_MODE_DESCRIPTOR_BUFFER);
    assert(gm_db_end_frame(&mgr, 1u));

    /* Frame 2 requests 256 bytes: only 128 bytes left at tail, and [0..384) is still live!
     * MUST fail wraparound safely and route draw to GM_DB_MODE_LEGACY_FALLBACK! */
    gm_db_slice_t s2;
    assert(!gm_db_alloc_resource_slice(&mgr, 256u, &s2));
    assert(mgr.res_ring.overflow_fallbacks == 1u);
    assert(mgr.res_ring.wrap_count == 0u);
    assert(gm_db_select_draw_path(&mgr, false) == GM_DB_MODE_LEGACY_FALLBACK);
    assert(mgr.legacy_fallback_draws == 1u);

    /* Reclaim Frame 1 -> Frame 2 can now wrap cleanly to offset 0! */
    gm_db_reclaim(&mgr, 1u);
    assert(mgr.res_ring.in_use == 0u && mgr.res_ring.tail == 384u && mgr.res_ring.head == 384u);
    assert(gm_db_alloc_resource_slice(&mgr, 256u, &s2));
    assert(s2.offset == 0u && s2.size == 256u);
    assert(mgr.res_ring.wrap_count == 1u);
    assert(gm_db_end_frame(&mgr, 2u));
    gm_db_reclaim(&mgr, 2u);
    assert(mgr.res_ring.in_use == 0u);
    assert(mgr.res_ring.head == mgr.res_ring.tail);

    /* 500-frame pipelined ring stress (2 frames in flight at all times). */
    for (uint64_t frame = 3u; frame <= 502u; ++frame) {
        if (frame >= 5u) gm_db_reclaim(&mgr, frame - 2u);
        gm_db_slice_t sl;
        assert(gm_db_alloc_resource_slice(&mgr, 192u, &sl));
        assert((sl.offset % 64u) == 0u);
        assert(sl.offset + sl.size <= mgr.res_ring.capacity);
        assert(gm_db_write_buffer_desc(&mgr, &sl, 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                       UINT64_C(0x300000000) + frame * 64u, 256u,
                                       VK_FORMAT_UNDEFINED));
        assert(gm_db_end_frame(&mgr, frame));
        /* Verify ring cursor invariant: head == (tail + in_use) % capacity. */
        assert(mgr.res_ring.head == (mgr.res_ring.tail + mgr.res_ring.in_use) % mgr.res_ring.capacity);
        assert(mgr.res_ring.in_use <= mgr.res_ring.capacity);
    }
    gm_db_reclaim(&mgr, 502u);
    assert(mgr.res_ring.in_use == 0u);
    assert(mgr.res_ring.wrap_count > 100u);

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_automatic_legacy_fallbacks(void) {
    /* 1. GARNET_DESC_BUFFER=0 kill-switch forces legacy Set-0/Set-1 fallback. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "0");
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(!dev.feats.descriptor_buffer);
        assert(!gm_db_is_enabled(&dev));

        gm_desc_buf_mgr_t mgr;
        assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
        assert(mgr.mode == GM_DB_MODE_LEGACY_FALLBACK);
        gm_db_slice_t sl;
        assert(!gm_db_alloc_resource_slice(&mgr, 64u, &sl));
        assert(gm_db_select_draw_path(&mgr, true) == GM_DB_MODE_LEGACY_FALLBACK);
        gm_db_mgr_destroy(&mgr);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }

    /* 2. Hardware missing VK_EXT_descriptor_buffer fails closed to legacy fallback. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mv.enable_all_v14_features = false;
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(!gm_db_is_enabled(&dev));
        gm_desc_buf_mgr_t mgr;
        assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
        assert(mgr.mode == GM_DB_MODE_LEGACY_FALLBACK);
        gm_db_mgr_destroy(&mgr);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }

    /* 3. OOM during 2nd ring (sampler ring) cleans up 1st ring with ZERO handle leaks! */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        mv.inject_oom_countdown = 2; /* 1st alloc (res_ring) succeeds, 2nd (smp_ring) OOMs */
        gm_desc_buf_mgr_t mgr;
        assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
        assert(mgr.mode == GM_DB_MODE_LEGACY_FALLBACK);
        assert(mgr.res_ring.buffer == VK_NULL_HANDLE && mgr.smp_ring.buffer == VK_NULL_HANDLE);
        gm_db_mgr_destroy(&mgr);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }
}

int main(void) {
    test_desc_buffer_alloc_write_and_bind();
    test_ring_wraparound_protection_and_stress();
    test_automatic_legacy_fallbacks();
    puts("PASS test-core-desc-buffer");
    return 0;
}
