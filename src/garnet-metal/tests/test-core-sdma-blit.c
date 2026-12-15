/*
 * test-core-sdma-blit.c - Linux ASan+UBSan behavioral test suite for
 * core/gm_sdma_blit.{h,c} and dedicated transfer queue discovery in gm_vk_device:
 * verifies removal of the 1 MiB copy cap, >= 1 MiB and > 16 MiB multi-chunk
 * segmentation, exact bounds/alignment/overlap/host-only fallback edges,
 * fail-closed read-only/OOB rejection, and transfer queue submission + quarantine.
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_sdma_blit.h"

typedef struct {
    uint64_t calls;
    uint64_t total_bytes;
    uint64_t expected_src_off;
    uint64_t expected_dst_off;
    uint64_t max_chunk_seen;
    int      fail_at_seg; /* >= 0: return -EAGAIN on that segment */
} sdma_rec_t;

static int test_async_chunk_cb(void *ctx,
                               VkBuffer src, uint64_t src_off,
                               VkBuffer dst, uint64_t dst_off,
                               uint64_t chunk_size,
                               uint64_t seg_index,
                               uint64_t seg_total) {
    (void)src; (void)dst;
    sdma_rec_t *r = (sdma_rec_t *)ctx;
    assert(seg_index == r->calls);
    assert(seg_index < seg_total);
    assert(src_off == r->expected_src_off);
    assert(dst_off == r->expected_dst_off);
    assert(chunk_size > 0ull && chunk_size <= GM_SDMA_BLIT_CHUNK_MAX_BYTES);
    assert((src_off & 3ull) == 0ull && (dst_off & 3ull) == 0ull && (chunk_size & 3ull) == 0ull);
    if (r->fail_at_seg >= 0 && (uint64_t)r->fail_at_seg == seg_index)
        return -EAGAIN;
    r->expected_src_off += chunk_size;
    r->expected_dst_off += chunk_size;
    r->total_bytes += chunk_size;
    if (chunk_size > r->max_chunk_seen) r->max_chunk_seen = chunk_size;
    r->calls++;
    return 0;
}

static uint64_t g_vk_copy_regions_total = 0ull;
static uint64_t g_vk_copy_bytes_total = 0ull;
static uint64_t g_vk_copy_max_region = 0ull;

static VKAPI_ATTR void VKAPI_CALL rec_vk_copy_buffer(VkCommandBuffer cmd,
                                                     VkBuffer src, VkBuffer dst,
                                                     uint32_t count, const VkBufferCopy *regions) {
    (void)cmd; (void)src; (void)dst;
    for (uint32_t i = 0u; i < count; ++i) {
        g_vk_copy_regions_total++;
        g_vk_copy_bytes_total += regions[i].size;
        if (regions[i].size > g_vk_copy_max_region)
            g_vk_copy_max_region = regions[i].size;
    }
}

static void test_transfer_queue_discovery_and_killswitch(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Dedicated SDMA transfer queue is default-ON for non-WS processes when RADV exposes
     * a transfer-only queue family. */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.async_transfer_on);
    assert(dev.transfer_qfi != dev.gfx_qfi);
    assert(dev.transfer_q != VK_NULL_HANDLE && dev.transfer_q != dev.gfx_q);
    gm_vk_device_close(&dev);

    /* WindowServer keeps async transfer OFF by default and even if GARNET_ASYNC_SDMA=1. */
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    assert(!dev.async_transfer_on);
    assert(dev.transfer_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    assert(!dev.async_transfer_on);
    assert(dev.transfer_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    /* GARNET_ASYNC_SDMA=0 kill-switch disables dedicated transfer queue for non-WS processes. */
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "0");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.async_transfer_on);
    assert(dev.transfer_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    /* GARNET_NO_ASYNC_SDMA=1 overrides default-ON and GARNET_ASYNC_SDMA=1 cleanly. */
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");
    mock_vk_set_env(&mv, "GARNET_NO_ASYNC_SDMA", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.async_transfer_on);
    assert(dev.transfer_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_routing_segmentation_and_edges(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.cmd_copy_buffer = rec_vk_copy_buffer;
    mock_vk_fill_platform(&mv, &plat);
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_cb_state_t cb;
    memset(&cb, 0, sizeof(cb));
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0x5001u;
    const VkBuffer bufA = (VkBuffer)(uintptr_t)0x6001u;
    const VkBuffer bufB = (VkBuffer)(uintptr_t)0x6002u;

    gm_sdma_blit_caps_t caps = gm_sdma_blit_caps_from_device(&dev, GARNET_SDMA_RING_F_KERNEL_ASYNC, false);
    gm_sdma_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    /* 1. < 1 MiB stays on inline fallback. */
    gm_sdma_copy_req_t req = {
        .src = bufA, .src_off = 0ull, .src_len = 2ull << 30,
        .dst = bufB, .dst_off = 0ull, .dst_len = 2ull << 30,
        .copy_size = (1ull << 20) - 4ull,
    };
    gm_sdma_copy_plan_t plan;
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK);
    assert(plan.reason == GM_SDMA_REASON_BELOW_THRESHOLD);
    assert(stats.fallback_copies == 1ull);

    /* 2. Exactly 1 MiB & 4 MiB route async (1 MiB cap removed!). */
    req.copy_size = 1ull << 20;
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 1ull);

    req.copy_size = 4ull << 20;
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 1ull);

    /* 3. Multi-chunk > 16 MiB (50 MiB = 16 + 16 + 16 + 2 MiB = 4 segments) via async_fn. */
    req.src_off = 4096ull;
    req.dst_off = 8192ull;
    req.copy_size = 50ull << 20;
    sdma_rec_t rec = {
        .expected_src_off = 4096ull,
        .expected_dst_off = 8192ull,
        .fail_at_seg = -1,
    };
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, test_async_chunk_cb, &rec, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 4ull);
    assert(rec.calls == 4ull && rec.total_bytes == (50ull << 20));
    assert(rec.max_chunk_seen == (16ull << 20));

    /* 4. > 64 segments (1 GiB + 4 B = 65 segments) exercises multi-batch vkCmdCopyBuffer emission. */
    g_vk_copy_regions_total = 0ull;
    g_vk_copy_bytes_total = 0ull;
    g_vk_copy_max_region = 0ull;
    req.src_off = 0ull;
    req.dst_off = 0ull;
    req.copy_size = (1024ull << 20) + 4ull;
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 65ull);
    assert(g_vk_copy_regions_total == 65ull);
    assert(g_vk_copy_bytes_total == req.copy_size);
    assert(g_vk_copy_max_region == (16ull << 20));

    /* 5. Mid-stream async_fn error safely falls back for remaining bytes. */
    g_vk_copy_bytes_total = 0ull;
    req.copy_size = 50ull << 20;
    sdma_rec_t fail_rec = { .expected_src_off = 0ull, .expected_dst_off = 0ull, .fail_at_seg = 2 };
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, test_async_chunk_cb, &fail_rec, &stats, &plan));
    assert(fail_rec.calls == 2ull && fail_rec.total_bytes == (32ull << 20));
    assert(g_vk_copy_bytes_total == (18ull << 20));

    /* 6. Edge fallbacks: unaligned offset/size, host-only, self-overlap vs non-overlapping same buffer. */
    req.copy_size = 4ull << 20;
    req.src_off = 2ull;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_UNALIGNED);

    req.src_off = 0ull;
    req.copy_size = (4ull << 20) + 2ull;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_UNALIGNED);

    req.copy_size = 4ull << 20;
    req.src_host_only = true;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_HOST_ONLY);
    req.src_host_only = false;

    /* Overlapping self-copy falls back; non-overlapping same-buffer copy routes async! */
    req.dst = bufA;
    req.src_off = 0ull;
    req.dst_off = 2ull << 20;
    req.copy_size = 4ull << 20;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_OVERLAP);

    req.dst_off = 4ull << 20;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 1ull);

    /* Kernel async flag alone OR Vulkan transfer queue alone enables async routing; disabled_by_env turns it off. */
    gm_sdma_blit_caps_t kern_only = { .sdma_ring_flags = GARNET_SDMA_RING_F_KERNEL_ASYNC };
    assert(gm_sdma_blit_plan_copy(&kern_only, &req).route == GM_SDMA_ROUTE_ASYNC_SDMA);
    gm_sdma_blit_caps_t xfer_only = { .has_vk_transfer_queue = true };
    assert(gm_sdma_blit_plan_copy(&xfer_only, &req).route == GM_SDMA_ROUTE_ASYNC_SDMA);
    gm_sdma_blit_caps_t killed = { .sdma_ring_flags = GARNET_SDMA_RING_F_KERNEL_ASYNC, .has_vk_transfer_queue = true, .disabled_by_env = true };
    assert(gm_sdma_blit_plan_copy(&killed, &req).route == GM_SDMA_ROUTE_INLINE_FALLBACK);

    /* 7. Fail-closed rejections: OOB/overflow and read-only dst fail CB. */
    req.dst = bufB;
    req.src_off = req.src_len - 4096ull;
    req.copy_size = 8192ull;
    assert(!gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);
    assert(cb.status == GM_CB_STATUS_ERROR && cb.error_code == -ERANGE);

    memset(&cb, 0, sizeof(cb));
    req.src_off = 0ull;
    req.copy_size = 4ull << 20;
    req.dst_read_only = true;
    assert(!gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -EACCES);
    assert(cb.status == GM_CB_STATUS_ERROR && cb.error_code == -EACCES);

    /* 8. Transfer queue submission + DEVICE_LOST quarantine. */
    assert(gm_sdma_blit_submit_transfer(&dev, cmd, VK_NULL_HANDLE, 0ull, VK_NULL_HANDLE, 0ull, VK_NULL_HANDLE) == VK_SUCCESS);
    assert(mv.submit_calls == 1u);
    mv.inject_device_lost = true;
    assert(gm_sdma_blit_submit_transfer(&dev, cmd, VK_NULL_HANDLE, 0ull, VK_NULL_HANDLE, 0ull, VK_NULL_HANDLE) == VK_ERROR_DEVICE_LOST);
    assert(gm_vk_is_quarantined(&dev));

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

typedef struct {
    gm_vk_device_t *dev;
    VkCommandBuffer xfer_cmd;
    VkSemaphore     wait_sem;
    uint64_t        wait_val;
    VkFence         fence;
    uint64_t        submits;
    uint64_t        bytes;
} sdma_xfer_cb_ctx_t;

static int test_transfer_queue_chunk_cb(void *ctx,
                                        VkBuffer src, uint64_t src_off,
                                        VkBuffer dst, uint64_t dst_off,
                                        uint64_t chunk_size,
                                        uint64_t seg_index,
                                        uint64_t seg_total) {
    (void)src; (void)src_off; (void)dst; (void)dst_off; (void)seg_total;
    sdma_xfer_cb_ctx_t *xc = (sdma_xfer_cb_ctx_t *)ctx;
    VkSemaphore ws = (seg_index == 0ull) ? xc->wait_sem : VK_NULL_HANDLE;
    uint64_t wv = (seg_index == 0ull) ? xc->wait_val : 0ull;
    VkResult r = gm_sdma_blit_submit_transfer(xc->dev, xc->xfer_cmd, ws, wv,
                                              VK_NULL_HANDLE, 0ull, xc->fence);
    if (r != VK_SUCCESS) return -EIO;
    xc->submits++;
    xc->bytes += chunk_size;
    return 0;
}

static void test_transfer_queue_caps_and_timeline_sync(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* Same queue family as gfx must NOT advertise a distinct Vulkan transfer queue. */
    gm_vk_device_t same_qfi = dev;
    same_qfi.transfer_qfi = same_qfi.gfx_qfi;
    gm_sdma_blit_caps_t same_caps = gm_sdma_blit_caps_from_device(&same_qfi, 0u, false);
    assert(!same_caps.has_vk_transfer_queue);

    /* Timeline wait/signal chaining succeeds when timeline_semaphore is enabled,
     * and fails closed with VK_ERROR_FEATURE_NOT_PRESENT when disabled. */
    const VkCommandBuffer xcmd = (VkCommandBuffer)(uintptr_t)0x5101u;
    const VkSemaphore tsem = (VkSemaphore)(uintptr_t)0x5201u;
    const VkFence fence = (VkFence)(uintptr_t)0x5301u;
    assert(gm_sdma_blit_submit_transfer(&dev, xcmd, tsem, 7ull, VK_NULL_HANDLE, 0ull, fence) == VK_SUCCESS);
    assert(mv.submit_calls == 1u);

    dev.feats.timeline_semaphore = false;
    assert(gm_sdma_blit_submit_transfer(&dev, xcmd, tsem, 8ull, VK_NULL_HANDLE, 0ull, fence) ==
           VK_ERROR_FEATURE_NOT_PRESENT);
    assert(mv.submit_calls == 1u);
    dev.feats.timeline_semaphore = true;

    /* End-to-end multi-chunk (> 16 MiB) transfer via async_fn -> gm_sdma_blit_submit_transfer. */
    gm_cb_state_t cb;
    memset(&cb, 0, sizeof(cb));
    gm_sdma_blit_caps_t caps = gm_sdma_blit_caps_from_device(&dev, GARNET_SDMA_RING_F_KERNEL_ASYNC, false);
    assert(caps.has_vk_transfer_queue);
    gm_sdma_copy_req_t req = {
        .src = (VkBuffer)(uintptr_t)0x6101u, .src_off = 0ull, .src_len = 64ull << 20,
        .dst = (VkBuffer)(uintptr_t)0x6102u, .dst_off = 0ull, .dst_len = 64ull << 20,
        .copy_size = 34ull << 20,
    };
    sdma_xfer_cb_ctx_t xc = {
        .dev = &dev, .xfer_cmd = xcmd, .wait_sem = tsem, .wait_val = 9ull, .fence = fence,
    };
    gm_sdma_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    gm_sdma_copy_plan_t plan;
    assert(gm_sdma_blit_record_copy(&dev, &cb, (VkCommandBuffer)(uintptr_t)0x5002u,
                                    &caps, &req, test_transfer_queue_chunk_cb, &xc, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 3ull);
    assert(xc.submits == 3ull && xc.bytes == (34ull << 20));
    assert(stats.async_copies == 1ull && stats.async_segments == 3ull);
    assert(mv.submit_calls == 4u);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_transfer_queue_discovery_and_killswitch();
    test_routing_segmentation_and_edges();
    test_transfer_queue_caps_and_timeline_sync();
    printf("PASS test-core-sdma-blit\n");
    return 0;
}
