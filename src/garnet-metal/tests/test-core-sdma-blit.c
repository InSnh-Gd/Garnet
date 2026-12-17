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

enum {
    DS_OP_COPY_BUF = 1,
    DS_OP_BARRIER  = 2,
    DS_OP_BUF2IMG  = 3,
    DS_OP_IMG2BUF  = 4,
};

typedef struct {
    int                ops[16];
    uint32_t           op_count;
    VkBuffer           last_copy_src;
    VkBuffer           last_copy_dst;
    uint32_t           total_buf_copy_regions;
    VkBufferCopy       buf_copy_regions[32];
    VkBuffer           last_b2i_buf;
    VkBufferImageCopy  last_b2i_bic;
    VkBuffer           last_i2b_buf;
    VkBufferImageCopy  last_i2b_bic;
    VkAccessFlags      last_bar_src_access;
    VkAccessFlags      last_bar_dst_access;
    VkPipelineStageFlags last_bar_src_stage;
    VkPipelineStageFlags last_bar_dst_stage;
} ds_rec_t;

static ds_rec_t g_ds_rec;

static void ds_rec_reset(void) {
    memset(&g_ds_rec, 0, sizeof(g_ds_rec));
}

static VKAPI_ATTR void VKAPI_CALL ds_vk_copy_buffer(VkCommandBuffer cmd,
                                                    VkBuffer src, VkBuffer dst,
                                                    uint32_t count, const VkBufferCopy *regions) {
    (void)cmd;
    if (g_ds_rec.op_count < 16u) g_ds_rec.ops[g_ds_rec.op_count++] = DS_OP_COPY_BUF;
    g_ds_rec.last_copy_src = src;
    g_ds_rec.last_copy_dst = dst;
    for (uint32_t i = 0u; i < count; ++i) {
        if (g_ds_rec.total_buf_copy_regions < 32u) {
            g_ds_rec.buf_copy_regions[g_ds_rec.total_buf_copy_regions] = regions[i];
        }
        g_ds_rec.total_buf_copy_regions++;
    }
}

static VKAPI_ATTR void VKAPI_CALL ds_vk_barrier(VkCommandBuffer cmd,
                                                VkPipelineStageFlags src_stage,
                                                VkPipelineStageFlags dst_stage,
                                                VkDependencyFlags dep_flags,
                                                uint32_t mb_count, const VkMemoryBarrier *mbs,
                                                uint32_t bmb_count, const VkBufferMemoryBarrier *bmbs,
                                                uint32_t imb_count, const VkImageMemoryBarrier *imbs) {
    (void)cmd; (void)dep_flags; (void)bmb_count; (void)bmbs; (void)imb_count; (void)imbs;
    if (g_ds_rec.op_count < 16u) g_ds_rec.ops[g_ds_rec.op_count++] = DS_OP_BARRIER;
    g_ds_rec.last_bar_src_stage = src_stage;
    g_ds_rec.last_bar_dst_stage = dst_stage;
    if (mb_count > 0u && mbs) {
        g_ds_rec.last_bar_src_access = mbs[0].srcAccessMask;
        g_ds_rec.last_bar_dst_access = mbs[0].dstAccessMask;
    }
}

static VKAPI_ATTR void VKAPI_CALL ds_vk_copy_buf_to_img(VkCommandBuffer cmd,
                                                        VkBuffer src_buf, VkImage dst_img,
                                                        VkImageLayout dst_lay,
                                                        uint32_t count, const VkBufferImageCopy *regions) {
    (void)cmd; (void)dst_img; (void)dst_lay;
    assert(count == 1u && regions != NULL);
    /* Every depth/stencil buffer<->image copy must satisfy VUID-07978 (4-byte alignment). */
    if (regions[0].imageSubresource.aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        assert((regions[0].bufferOffset & 3ull) == 0ull);
    }
    if (g_ds_rec.op_count < 16u) g_ds_rec.ops[g_ds_rec.op_count++] = DS_OP_BUF2IMG;
    g_ds_rec.last_b2i_buf = src_buf;
    g_ds_rec.last_b2i_bic = regions[0];
}

static VKAPI_ATTR void VKAPI_CALL ds_vk_copy_img_to_buf(VkCommandBuffer cmd,
                                                        VkImage src_img, VkImageLayout src_lay,
                                                        VkBuffer dst_buf,
                                                        uint32_t count, const VkBufferImageCopy *regions) {
    (void)cmd; (void)src_img; (void)src_lay;
    assert(count == 1u && regions != NULL);
    if (regions[0].imageSubresource.aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        assert((regions[0].bufferOffset & 3ull) == 0ull);
    }
    if (g_ds_rec.op_count < 16u) g_ds_rec.ops[g_ds_rec.op_count++] = DS_OP_IMG2BUF;
    g_ds_rec.last_i2b_buf = dst_buf;
    g_ds_rec.last_i2b_bic = regions[0];
}

typedef struct {
    bool     fail_oom;
    VkBuffer scratch_buf;
    uint64_t scratch_off;
    uint64_t last_req_bytes;
    uint32_t calls;
} ds_scratch_mock_t;

static bool ds_scratch_alloc_cb(void *ctx, uint64_t min_bytes,
                                VkBuffer *out_buf, uint64_t *out_off) {
    ds_scratch_mock_t *sm = (ds_scratch_mock_t *)ctx;
    sm->calls++;
    sm->last_req_bytes = min_bytes;
    if (sm->fail_oom) return false;
    *out_buf = sm->scratch_buf;
    *out_off = sm->scratch_off;
    return true;
}

static void test_ds_unaligned_staging_and_aspect_bpp(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.cmd_copy_buffer = ds_vk_copy_buffer;
    vk.cmd_pipeline_barrier = ds_vk_barrier;
    vk.cmd_copy_buffer_to_image = ds_vk_copy_buf_to_img;
    vk.cmd_copy_image_to_buffer = ds_vk_copy_img_to_buf;
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0x7001u;
    const VkBuffer user_buf = (VkBuffer)(uintptr_t)0x7101u;
    const VkBuffer scratch_buf = (VkBuffer)(uintptr_t)0x7201u;
    const VkImage ds_img = (VkImage)(uintptr_t)0x7301u;
    const gm_fmt_info_t *d32s8 = gm_fmt_lookup(GM_PF_Depth32Float_Stencil8);
    const gm_fmt_info_t *s8 = gm_fmt_lookup(GM_PF_Stencil8);
    const gm_fmt_info_t *d16 = gm_fmt_lookup(GM_PF_Depth16Unorm);
    assert(d32s8 && s8 && d16);

    gm_cb_state_t cb;
    gm_buf_tex_copy_plan_t plan;
    ds_scratch_mock_t sm;

    /* 1. Depth32Float_Stencil8 stencil-only (1 B/texel), tight bpr=5, aligned offset=4 -> direct copy. */
    memset(&cb, 0, sizeof(cb));
    memset(&sm, 0, sizeof(sm));
    sm.scratch_buf = scratch_buf;
    ds_rec_reset();
    gm_buf_tex_copy_req_t req = {
        .dir = GM_BUF_TEX_DIR_BUF_TO_TEX,
        .buf = user_buf, .buf_vk_base = 0ull, .buf_mtl_off = 4ull, .buf_mtl_len = 24ull,
        .bytes_per_row = 5ull, .bytes_per_image = 0ull,
        .img = ds_img, .img_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .vk_fmt = d32s8->vk_fmt, .tex_mtl_fmt = GM_PF_Depth32Float_Stencil8,
        .fmt_bpp = d32s8->bytes_per_block, .block_dim = 1u,
        .fmt_copy_aspect = d32s8->copy_aspect,
        .blit_options = GM_BLIT_OPT_STENCIL_FROM_DEPTH_STENCIL,
        .is_depth_stencil = true, .is_3d = false,
        .ext_w = 5u, .ext_h = 4u, .ext_d = 1u,
    };
    assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &req, ds_scratch_alloc_cb, &sm, &plan));
    assert(plan.valid && !plan.needs_staging && plan.tight_layout);
    assert(plan.copy_aspect == VK_IMAGE_ASPECT_STENCIL_BIT && plan.copy_bpp == 1u);
    assert(plan.buffer_row_length == 5u && plan.span_bytes == 20ull);
    assert(sm.calls == 0u && g_ds_rec.op_count == 1u && g_ds_rec.ops[0] == DS_OP_BUF2IMG);
    assert(g_ds_rec.last_b2i_buf == user_buf && g_ds_rec.last_b2i_bic.bufferOffset == 4ull);
    assert(g_ds_rec.last_b2i_bic.bufferRowLength == 5u);

    /* 2. Depth32Float_Stencil8 stencil-only (1 B), non-tight bpr=16, unaligned offset=1 (BUF_TO_TEX). */
    memset(&cb, 0, sizeof(cb));
    memset(&sm, 0, sizeof(sm));
    sm.scratch_buf = scratch_buf;
    ds_rec_reset();
    req.buf_mtl_off = 1ull;
    req.buf_mtl_len = 54ull; /* 1 + (3*16 + 5) = 54: exact tight tail allowed */
    req.bytes_per_row = 16ull;
    assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &req, ds_scratch_alloc_cb, &sm, &plan));
    assert(plan.valid && plan.needs_staging && !plan.tight_layout);
    assert(plan.copy_bpp == 1u && plan.buffer_row_length == 16u);
    assert(plan.span_bytes == 53ull && plan.scratch_bytes == 56ull);
    assert(sm.calls == 1u && sm.last_req_bytes == 56ull);
    assert(g_ds_rec.op_count == 3u &&
           g_ds_rec.ops[0] == DS_OP_COPY_BUF &&
           g_ds_rec.ops[1] == DS_OP_BARRIER &&
           g_ds_rec.ops[2] == DS_OP_BUF2IMG);
    assert(g_ds_rec.last_copy_src == user_buf && g_ds_rec.last_copy_dst == scratch_buf);
    assert(g_ds_rec.total_buf_copy_regions == 1u &&
           g_ds_rec.buf_copy_regions[0].srcOffset == 1ull &&
           g_ds_rec.buf_copy_regions[0].dstOffset == 0ull &&
           g_ds_rec.buf_copy_regions[0].size == 53ull);
    assert(g_ds_rec.last_bar_src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
           g_ds_rec.last_bar_dst_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
           g_ds_rec.last_bar_src_access == VK_ACCESS_TRANSFER_WRITE_BIT &&
           g_ds_rec.last_bar_dst_access == VK_ACCESS_TRANSFER_READ_BIT);
    assert(g_ds_rec.last_b2i_buf == scratch_buf && g_ds_rec.last_b2i_bic.bufferOffset == 0ull &&
           g_ds_rec.last_b2i_bic.bufferRowLength == 16u);

    /* 3. Depth32Float_Stencil8 stencil-only (1 B), non-tight bpr=16, unaligned offset=1 (TEX_TO_BUF):
     * packs tightly into scratch then copies row-by-row to preserve dst padding bytes. */
    memset(&cb, 0, sizeof(cb));
    memset(&sm, 0, sizeof(sm));
    sm.scratch_buf = scratch_buf;
    ds_rec_reset();
    req.dir = GM_BUF_TEX_DIR_TEX_TO_BUF;
    req.img_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &req, ds_scratch_alloc_cb, &sm, &plan));
    assert(plan.valid && plan.needs_staging && !plan.tight_layout);
    assert(plan.tight_total_bytes == 20ull && plan.scratch_bytes == 20ull);
    assert(sm.calls == 1u && sm.last_req_bytes == 20ull);
    assert(g_ds_rec.op_count == 3u &&
           g_ds_rec.ops[0] == DS_OP_IMG2BUF &&
           g_ds_rec.ops[1] == DS_OP_BARRIER &&
           g_ds_rec.ops[2] == DS_OP_COPY_BUF);
    assert(g_ds_rec.last_i2b_buf == scratch_buf && g_ds_rec.last_i2b_bic.bufferOffset == 0ull &&
           g_ds_rec.last_i2b_bic.bufferRowLength == 0u);
    assert(g_ds_rec.last_copy_src == scratch_buf && g_ds_rec.last_copy_dst == user_buf);
    assert(g_ds_rec.total_buf_copy_regions == 4u);
    for (uint32_t r = 0u; r < 4u; ++r) {
        assert(g_ds_rec.buf_copy_regions[r].srcOffset == (uint64_t)r * 5ull);
        assert(g_ds_rec.buf_copy_regions[r].dstOffset == 1ull + (uint64_t)r * 16ull);
        assert(g_ds_rec.buf_copy_regions[r].size == 5ull);
    }

    /* 4. Depth32Float_Stencil8 depth-only (4 B/texel): tight bpr=20 & non-tight bpr=32. */
    memset(&cb, 0, sizeof(cb));
    memset(&sm, 0, sizeof(sm));
    sm.scratch_buf = scratch_buf;
    ds_rec_reset();
    req.dir = GM_BUF_TEX_DIR_BUF_TO_TEX;
    req.img_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    req.blit_options = GM_BLIT_OPT_DEPTH_FROM_DEPTH_STENCIL;
    req.buf_vk_base = 0ull;
    req.buf_mtl_off = 0ull;
    req.buf_mtl_len = 80ull;
    req.bytes_per_row = 20ull; /* 5 * 4 B (previously rejected/corrupted by bpp=8!) */
    assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &req, ds_scratch_alloc_cb, &sm, &plan));
    assert(plan.valid && !plan.needs_staging && plan.tight_layout);
    assert(plan.copy_aspect == VK_IMAGE_ASPECT_DEPTH_BIT && plan.copy_bpp == 4u);
    assert(plan.buffer_row_length == 5u && g_ds_rec.last_b2i_bic.bufferRowLength == 5u);

    req.bytes_per_row = 32ull;
    req.buf_mtl_len = 128ull;
    req.buf_vk_base = 2ull; /* Non-zero base rdna4VkOffset makes total offset 2 -> must stage! */
    req.buf_mtl_off = 0ull;
    ds_rec_reset();
    assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &req, ds_scratch_alloc_cb, &sm, &plan));
    assert(plan.valid && plan.needs_staging && plan.total_buf_off == 2ull);
    assert(plan.copy_bpp == 4u && plan.buffer_row_length == 8u && plan.span_bytes == 116ull);
    assert(g_ds_rec.op_count == 3u && g_ds_rec.buf_copy_regions[0].srcOffset == 2ull);
    assert(g_ds_rec.last_b2i_bic.bufferOffset == 0ull && g_ds_rec.last_b2i_bic.bufferRowLength == 8u);

    /* Non-zero base=2 + mtl_off=2 -> total_buf_off=4 (aligned, no staging!). */
    req.buf_vk_base = 2ull;
    req.buf_mtl_off = 2ull;
    sm.calls = 0u;
    ds_rec_reset();
    assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &req, ds_scratch_alloc_cb, &sm, &plan));
    assert(plan.valid && !plan.needs_staging && plan.total_buf_off == 4ull);
    assert(sm.calls == 0u && g_ds_rec.op_count == 1u && g_ds_rec.last_b2i_bic.bufferOffset == 4ull);

    /* 5. Stencil8 with offset=1 and offset=3 (both directions, tight layout). */
    const uint64_t s8_offs[2] = { 1ull, 3ull };
    for (int oi = 0; oi < 2; ++oi) {
        for (int dir = 0; dir < 2; ++dir) {
            memset(&cb, 0, sizeof(cb));
            memset(&sm, 0, sizeof(sm));
            sm.scratch_buf = scratch_buf;
            ds_rec_reset();
            gm_buf_tex_copy_req_t sreq = {
                .dir = (dir == 0) ? GM_BUF_TEX_DIR_BUF_TO_TEX : GM_BUF_TEX_DIR_TEX_TO_BUF,
                .buf = user_buf, .buf_vk_base = 0ull, .buf_mtl_off = s8_offs[oi], .buf_mtl_len = 64ull,
                .bytes_per_row = 7ull, .img = ds_img,
                .img_layout = (dir == 0) ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                                         : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .vk_fmt = s8->vk_fmt, .tex_mtl_fmt = GM_PF_Stencil8,
                .fmt_bpp = s8->bytes_per_block, .block_dim = 1u,
                .fmt_copy_aspect = s8->copy_aspect, .blit_options = GM_BLIT_OPT_NONE,
                .is_depth_stencil = true, .ext_w = 7u, .ext_h = 3u, .ext_d = 1u,
            };
            assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &sreq, ds_scratch_alloc_cb, &sm, &plan));
            assert(plan.valid && plan.needs_staging && plan.tight_layout);
            assert(plan.copy_bpp == 1u && plan.span_bytes == 21ull && plan.scratch_bytes == 24ull);
            assert(g_ds_rec.op_count == 3u && g_ds_rec.ops[1] == DS_OP_BARRIER);
            if (dir == 0) {
                assert(g_ds_rec.ops[0] == DS_OP_COPY_BUF && g_ds_rec.ops[2] == DS_OP_BUF2IMG);
                assert(g_ds_rec.buf_copy_regions[0].srcOffset == s8_offs[oi]);
            } else {
                assert(g_ds_rec.ops[0] == DS_OP_IMG2BUF && g_ds_rec.ops[2] == DS_OP_COPY_BUF);
                assert(g_ds_rec.buf_copy_regions[0].dstOffset == s8_offs[oi]);
                assert(g_ds_rec.buf_copy_regions[0].size == 21ull);
            }
        }
    }

    /* 6. Depth16Unorm with offset=2 (both directions). */
    for (int dir = 0; dir < 2; ++dir) {
        memset(&cb, 0, sizeof(cb));
        memset(&sm, 0, sizeof(sm));
        sm.scratch_buf = scratch_buf;
        ds_rec_reset();
        gm_buf_tex_copy_req_t dreq = {
            .dir = (dir == 0) ? GM_BUF_TEX_DIR_BUF_TO_TEX : GM_BUF_TEX_DIR_TEX_TO_BUF,
            .buf = user_buf, .buf_vk_base = 0ull, .buf_mtl_off = 2ull, .buf_mtl_len = 64ull,
            .bytes_per_row = 10ull, .img = ds_img,
            .img_layout = (dir == 0) ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                                     : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .vk_fmt = d16->vk_fmt, .tex_mtl_fmt = GM_PF_Depth16Unorm,
            .fmt_bpp = d16->bytes_per_block, .block_dim = 1u,
            .fmt_copy_aspect = d16->copy_aspect, .blit_options = GM_BLIT_OPT_NONE,
            .is_depth_stencil = true, .ext_w = 5u, .ext_h = 3u, .ext_d = 1u,
        };
        assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &dreq, ds_scratch_alloc_cb, &sm, &plan));
        assert(plan.valid && plan.needs_staging && plan.copy_bpp == 2u);
        assert(plan.copy_aspect == VK_IMAGE_ASPECT_DEPTH_BIT && plan.scratch_bytes == 32ull);
        assert(g_ds_rec.op_count == 3u && g_ds_rec.ops[1] == DS_OP_BARRIER);
    }

    /* 7. X32_Stencil8 view without explicit MTLBlitOptionStencilFromDepthStencil selects STENCIL + bpp=1. */
    memset(&cb, 0, sizeof(cb));
    memset(&sm, 0, sizeof(sm));
    sm.scratch_buf = scratch_buf;
    ds_rec_reset();
    gm_buf_tex_copy_req_t xreq = {
        .dir = GM_BUF_TEX_DIR_TEX_TO_BUF,
        .buf = user_buf, .buf_vk_base = 1ull, .buf_mtl_off = 2ull, .buf_mtl_len = 64ull,
        .bytes_per_row = 8ull, .img = ds_img, .img_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .vk_fmt = d32s8->vk_fmt, .tex_mtl_fmt = GM_PF_X32_Stencil8,
        .fmt_bpp = d32s8->bytes_per_block, .block_dim = 1u,
        .fmt_copy_aspect = d32s8->copy_aspect, .blit_options = GM_BLIT_OPT_NONE,
        .is_depth_stencil = false, /* aspect resolution must still treat STENCIL as DS */
        .ext_w = 8u, .ext_h = 2u, .ext_d = 1u,
    };
    assert(gm_buf_tex_record_copy(&dev, &cb, cmd, &xreq, ds_scratch_alloc_cb, &sm, &plan));
    assert(plan.valid && plan.needs_staging && plan.total_buf_off == 3ull);
    assert(plan.copy_aspect == VK_IMAGE_ASPECT_STENCIL_BIT && plan.copy_bpp == 1u);
    assert(g_ds_rec.last_i2b_bic.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(g_ds_rec.buf_copy_regions[0].dstOffset == 3ull && g_ds_rec.buf_copy_regions[0].size == 16ull);

    /* 8. Scratch OOM and unaligned scratch fail closed with zero Vulkan copies emitted. */
    memset(&cb, 0, sizeof(cb));
    memset(&sm, 0, sizeof(sm));
    sm.fail_oom = true;
    ds_rec_reset();
    assert(!gm_buf_tex_record_copy(&dev, &cb, cmd, &xreq, ds_scratch_alloc_cb, &sm, &plan));
    assert(plan.valid && plan.needs_staging);
    assert(cb.status == GM_CB_STATUS_ERROR && cb.error_code == -ENOMEM);
    assert(g_ds_rec.op_count == 0u);

    memset(&cb, 0, sizeof(cb));
    memset(&sm, 0, sizeof(sm));
    sm.scratch_buf = scratch_buf;
    sm.scratch_off = 2ull; /* Unaligned scratch offset must be refused fail-closed */
    ds_rec_reset();
    assert(!gm_buf_tex_record_copy(&dev, &cb, cmd, &xreq, ds_scratch_alloc_cb, &sm, &plan));
    assert(cb.status == GM_CB_STATUS_ERROR && cb.error_code == -ENOMEM);
    assert(g_ds_rec.op_count == 0u);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_transfer_queue_discovery_and_killswitch();
    test_routing_segmentation_and_edges();
    test_transfer_queue_caps_and_timeline_sync();
    test_ds_unaligned_staging_and_aspect_bpp();
    printf("PASS test-core-sdma-blit\n");
    return 0;
}
