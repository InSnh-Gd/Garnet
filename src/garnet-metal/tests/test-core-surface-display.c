/*
 * test-core-surface-display.c - Linux ASan+UBSan behavioral test suite for
 * gm_surface_display & gm_texture_format: WindowServer OPTIMAL VRAM surface
 * cache (GFX12 DCC MUTABLE_FORMAT_BIT + VkImageFormatListCreateInfo, capture
 * exclusion, Class 2 write-observed admission, 50 ms idle flush, lock rank
 * surface_mu -> pool_mu), adaptive condvar Present Hold wakeup on COMP and
 * superseded slot, IOSurface linear VkImage reuse cache, and HIC bounds.
 */
#include "mock_vk_device.h"
#include "core/gm_surface_display.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint32_t flushed_count;
    uint32_t last_sid;
} flush_ctx_t;

static void on_vs_flush(void *ctx, const gm_vram_surf_entry_t *e) {
    flush_ctx_t *fc = (flush_ctx_t *)ctx;
    fc->flushed_count++;
    fc->last_sid = e->iosurface_id;
}

static void test_ws_vram_surface_cache_and_dcc(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);

    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 0u);

    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);
    assert(vc.enabled);

    /* Capture callers are excluded from OPTIMAL VRAM residency. */
    assert(gm_vs_caller_is_capture("SCStreamFrameCapture"));
    assert(gm_vs_caller_is_capture("CGDisplayCreateImage"));
    assert(!gm_vs_caller_is_capture("WindowServerComposite"));

    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0u;
    assert(gm_vs_cache_observe_and_bind(&vc, 100u, 1920u, 1080u, 80u,
                                        "SCStreamCapture", 1000u, &img, &vs_id) == VK_ERROR_NOT_PERMITTED_KHR);
    assert(img == VK_NULL_HANDLE);
    assert(vc.capture_exclusions == 1u);

    /* Class 2 admission: first write records observation, second promotes to OPTIMAL VRAM
     * with VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT + VkImageFormatListCreateInfo. */
    assert(gm_vs_cache_observe_and_bind(&vc, 200u, 1920u, 1080u, 80u,
                                        "WindowServerComposite", 2000u, &img, &vs_id) == VK_INCOMPLETE);
    assert(img == VK_NULL_HANDLE);

    assert(gm_vs_cache_observe_and_bind(&vc, 200u, 1920u, 1080u, 80u,
                                        "WindowServerComposite", 3000u, &img, &vs_id) == VK_SUCCESS);
    assert(img != VK_NULL_HANDLE && vs_id != 0u);
    assert(mock.last_image_had_mutable_fmt_list == 1u);

    /* Mark dirty and verify 50 ms idle flush threshold. */
    gm_vs_cache_mark_dirty(&vc, vs_id, 10000000ull);
    flush_ctx_t fc = { 0 };
    assert(gm_vs_cache_flush_idle(&vc, 10000000ull + 20000000ull, on_vs_flush, &fc) == 0u);
    assert(gm_vs_cache_flush_idle(&vc, 10000000ull + GM_VS_IDLE_FLUSH_NS + 1u, on_vs_flush, &fc) == 1u);
    assert(fc.flushed_count == 1u && fc.last_sid == 200u);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_dispflip_t *df;
    int            slot;
    bool           use_comp;
} wake_arg_t;

static void *waker_thread(void *arg) {
    wake_arg_t *wa = (wake_arg_t *)arg;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 2000000 }; /* 2 ms */
    nanosleep(&ts, NULL);
    if (wa->use_comp) {
        gm_dispflip_note_frame(wa->df, true, 5000000ull);
    } else {
        gm_dispflip_supersede_older(wa->df, 42u, 99u);
    }
    return NULL;
}

static void test_present_hold_condvar_wakeups(void) {
    gm_dispflip_t df;
    gm_dispflip_init(&df, 4u);

    gm_rect_t dmg = { 0, 0, 1920, 1080 };
    int slot = gm_dispflip_acquire_slot(&df, 42u, 10u, &dmg);
    assert(slot >= 0);

    /* Arm adaptive hold via single-pass frame, then wake immediately via COMP commit. */
    gm_dispflip_note_frame(&df, false, 1000000ull);
    assert(df.hold_armed);

    pthread_t th;
    wake_arg_t wa = { .df = &df, .slot = slot, .use_comp = true };
    assert(pthread_create(&th, NULL, waker_thread, &wa) == 0);
    int woken = gm_dispflip_present_hold_wait(&df, slot, 50000000ull);
    pthread_join(th, NULL);
    assert(woken == 1);
    assert(df.wake_comp_count >= 1u);

    /* Now test wakeup via superseded slot. */
    gm_dispflip_note_frame(&df, false, 6000000ull);
    wa.use_comp = false;
    assert(pthread_create(&th, NULL, waker_thread, &wa) == 0);
    woken = gm_dispflip_present_hold_wait(&df, slot, 50000000ull);
    pthread_join(th, NULL);
    assert(woken == 1);
    assert(df.wake_superseded_count >= 1u);

    gm_dispflip_complete_slot(&df, slot);
    gm_dispflip_destroy(&df);
}

static void test_impcache_and_hic_bounds(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_impcache_t ic;
    gm_impcache_init(&ic, &vkd, false, 0u);

    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
    assert(vk.allocate_memory(vkd.dev, &mai, NULL, &mem) == VK_SUCCESS);
    VkImage img = VK_NULL_HANDLE;
    VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);

    gm_imp_key_t k = { .iosurface_id = 77u, .width = 64u, .height = 64u, .mtl_fmt = 80u, .bytes_per_row = 256u };
    assert(gm_impcache_insert(&ic, &k, mem, img, 1000u));

    VkDeviceMemory got_mem = VK_NULL_HANDLE;
    VkImage got_img = VK_NULL_HANDLE;
    bool inited = false;
    assert(gm_impcache_lookup(&ic, &k, 2000u, &got_mem, &got_img, &inited));
    assert(got_mem == mem && got_img == img && !inited);

    gm_impcache_unref(&ic, mem, 2000u);
    gm_impcache_unref(&ic, mem, 2000u);
    assert(gm_impcache_evict_idle(&ic, 2000u + GM_IMPCACHE_IDLE_NS + 1u) == 1u);

    /* HIC bounds & read-threshold guard. */
    assert(gm_hic_can_transfer(true, false, true, false, 16384u, 64u,
                               0u, 0u, 0u, 64u, 64u, 1u, 64u, 64u, 1u));
    assert(!gm_hic_can_transfer(true, false, true, false, 16384u, 64u,
                                32u, 0u, 0u, 40u, 64u, 1u, 64u, 64u, 1u));
    assert(!gm_hic_can_transfer(true, false, true, true, 128u * 1024u, 64u,
                                0u, 0u, 0u, 64u, 64u, 1u, 64u, 64u, 1u));

    gm_impcache_destroy(&ic);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

int main(void) {
    test_ws_vram_surface_cache_and_dcc();
    test_present_hold_condvar_wakeups();
    test_impcache_and_hic_bounds();
    printf("PASS test-core-surface-display\n");
    return 0;
}
