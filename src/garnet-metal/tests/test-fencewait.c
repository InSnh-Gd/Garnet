/*
 * test-fencewait.c - Clean-room C11 behavioral tests for cross-CB ordered fence
 * completion, 4-deep bounded scheduler ordering, and fail-closed fault termination.
 */
#include "mock_vk_device.h"
#include "core/gm_command_sched.h"

#include <assert.h>
#include <stdio.h>

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 16ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);

    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

    /* Submit 4 ordered CBs across GFX & compute queues, verify strict FIFO completion. */
    gm_cb_state_t cbs[4];
    for (uint32_t i = 0u; i < 4u; ++i) {
        gm_cb_state_init(&cbs[i], 100u + i, (VkCommandBuffer)(uintptr_t)(0x1000u + i));
        cbs[i].uses_compute_queue = (i % 2u == 1u);
        assert(gm_cmd_sched_submit(&sched, &cbs[i]) == VK_SUCCESS);
        assert(cbs[i].signal_val > 0u);
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        gm_cb_state_t *done = gm_cmd_sched_complete_next_fifo(&sched);
        assert(done == &cbs[i]);
        assert(done->status == GM_CB_STATUS_COMPLETED);
        gm_cb_state_destroy(&cbs[i]);
    }
    assert(gm_cmd_sched_complete_next_fifo(&sched) == NULL);

    /* Fault quarantine causes fail-closed rejection on subsequent submits. */
    gm_vk_quarantine(&dev, VK_ERROR_DEVICE_LOST);
    gm_cb_state_t bad_cb;
    gm_cb_state_init(&bad_cb, 200u, (VkCommandBuffer)(uintptr_t)0x2000u);
    assert(gm_cmd_sched_submit(&sched, &bad_cb) == VK_ERROR_DEVICE_LOST);
    assert(bad_cb.status == GM_CB_STATUS_ERROR);
    gm_cb_state_destroy(&bad_cb);

    gm_cmd_sched_destroy(&sched);
    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
    printf("PASS test-fencewait\n");
    return 0;
}
