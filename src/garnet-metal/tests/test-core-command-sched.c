/*
 * test-core-command-sched.c - Linux ASan+UBSan Mock-VkDevice suite for
 * core/gm_command_sched.c:
 * 4-deep bounded multi-CB pipelining & serial-queue kill-switch, submit-time
 * superseded dispCopyVk elision, strict FIFO completion, CB-scoped Managed dirty
 * upload filtering vs fail-closed indirect global drain, narrowed GFX12 barrier
 * dstStage (never ALL_COMMANDS_BIT), NoCopy read-only writeback refusal, and
 * deferred IOSurface publication for both linear and copy-back surfaces.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_command_sched.h"

static void test_pipelining_fifo_and_superseded_dispcopy(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);

    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);
    assert(sched.max_inflight == 4u);

    gm_cb_state_t cbs[5];
    for (int i = 0; i < 5; ++i) {
        gm_cb_state_init(&cbs[i], (uint64_t)(i + 1), (VkCommandBuffer)(uintptr_t)(0x5000 + i));
    }

    /* CB 0 & CB 1 target the same display surface sid=42; CB 1 supersedes CB 0's dispCopyVk. */
    cbs[0].has_disp_copy = true;
    cbs[0].disp_sid = 42u;
    cbs[0].disp_commit_order = 10ull;
    cbs[0].disp_copy_cmd = (VkCommandBuffer)(uintptr_t)0x6001u;

    cbs[1].has_disp_copy = true;
    cbs[1].disp_sid = 42u;
    cbs[1].disp_commit_order = 11ull;
    cbs[1].disp_copy_cmd = (VkCommandBuffer)(uintptr_t)0x6002u;

    assert(gm_cmd_sched_submit(&sched, &cbs[0]) == VK_SUCCESS);
    assert(gm_cmd_sched_submit(&sched, &cbs[1]) == VK_SUCCESS);
    assert(cbs[0].disp_copy_superseded && sched.disp_copies_elided == 1ull);
    assert(gm_cmd_sched_submit(&sched, &cbs[2]) == VK_SUCCESS);
    assert(gm_cmd_sched_submit(&sched, &cbs[3]) == VK_SUCCESS);
    /* 5th concurrent CB hits 4-deep cap -> VK_NOT_READY. */
    assert(gm_cmd_sched_submit(&sched, &cbs[4]) == VK_NOT_READY);

    /* Strict FIFO completion order. */
    for (int i = 0; i < 4; ++i) {
        gm_cb_state_t *done = gm_cmd_sched_complete_next_fifo(&sched);
        assert(done == &cbs[i] && done->status == GM_CB_STATUS_COMPLETED);
    }
    assert(gm_cmd_sched_complete_next_fifo(&sched) == NULL);

    for (int i = 0; i < 5; ++i) gm_cb_state_destroy(&cbs[i]);
    gm_cmd_sched_destroy(&sched);

    /* Serial-queue kill-switch forces depth 1. */
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, true) == VK_SUCCESS);
    assert(sched.max_inflight == 1u);
    gm_cmd_sched_destroy(&sched);

    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_cb_scoped_managed_filter_and_gfx12_dst_stage(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

    gm_managed_buf_t b_touched, b_untouched;
    assert(gm_managed_buf_create(&mmgr, 128ull << 10, false, NULL, &b_touched) == VK_SUCCESS);
    assert(gm_managed_buf_create(&mmgr, 128ull << 10, false, NULL, &b_untouched) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mmgr, &b_touched, mv.mock_clock_ns) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mmgr, &b_untouched, mv.mock_clock_ns) == VK_SUCCESS);
    assert(gm_managed_did_modify_range(&mmgr, &b_touched, 0ull, 4096ull));
    assert(gm_managed_did_modify_range(&mmgr, &b_untouched, 0ull, 4096ull));

    /* CB 1 touches ONLY b_touched -> b_untouched stays dirty (CB-scoped filter). */
    gm_cb_state_t cb1;
    gm_cb_state_init(&cb1, 1ull, (VkCommandBuffer)(uintptr_t)0x7001u);
    cb1.segment_work_mask = GM_SEG_WORK_COMPUTE;
    assert(gm_cb_touch_managed(&cb1, &b_touched));

    uint32_t uploaded = gm_cmd_sched_prepare_managed_uploads(&sched, &cb1, (VkCommandBuffer)(uintptr_t)0x7002u);
    assert(uploaded == 1u && sched.managed_cb_scoped_flushes == 1ull);
    assert(b_touched.dirty.count == 0u && b_untouched.dirty.count == 1u);

    /* Narrowed GFX12 barrier dstStage: strictly COMPUTE_SHADER_BIT (never ALL_COMMANDS_BIT). */
    assert(mv.last_barrier_dst_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    assert((mv.last_barrier_dst_stage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) == 0u);

    /* Non-indirect render segment narrows to VERTEX_INPUT|VERTEX_SHADER|FRAGMENT_SHADER. */
    VkPipelineStageFlags rstage = gm_sched_narrow_dst_stage(GM_SEG_WORK_RENDER_DRAW);
    assert((rstage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) == 0u);
    assert((rstage & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT) == 0u);
    assert((rstage & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) != 0u);

    /* CB 2 sets uses_indirect_addressing -> fail-closed global drain flushes b_untouched! */
    gm_cb_state_t cb2;
    gm_cb_state_init(&cb2, 2ull, (VkCommandBuffer)(uintptr_t)0x7003u);
    cb2.segment_work_mask = GM_SEG_WORK_COMPUTE | GM_SEG_WORK_BLIT;
    gm_cb_mark_indirect_addressing(&cb2);
    uploaded = gm_cmd_sched_prepare_managed_uploads(&sched, &cb2, (VkCommandBuffer)(uintptr_t)0x7004u);
    assert(uploaded == 1u && sched.managed_global_flushes == 1ull);
    assert(b_untouched.dirty.count == 0u);

    /* Linear & copy-back IOSurface writes BOTH set schedule_after_publish = true. */
    gm_cb_note_iosurface_write(&cb1, true);
    assert(cb1.schedule_after_publish);
    gm_cb_note_iosurface_write(&cb2, false);
    assert(cb2.schedule_after_publish);

    /* Read-only NoCopy writeback refusal fails CB and blocks submission. */
    assert(!gm_cb_check_writeback_writable(&cb1, true));
    assert(cb1.status == GM_CB_STATUS_ERROR);
    assert(gm_cmd_sched_submit(&sched, &cb1) == VK_ERROR_NOT_PERMITTED_KHR);

    gm_cb_state_destroy(&cb1);
    gm_cb_state_destroy(&cb2);
    gm_managed_buf_destroy(&mmgr, &b_touched, 0ull);
    gm_managed_buf_destroy(&mmgr, &b_untouched, 0ull);
    gm_cmd_sched_destroy(&sched);
    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_pipelining_fifo_and_superseded_dispcopy();
    test_cb_scoped_managed_filter_and_gfx12_dst_stage();
    puts("PASS test-core-command-sched");
    return 0;
}
