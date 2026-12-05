/*
 * test-impcache.c - Clean-room C11 behavioral tests for gm_impcache_t:
 * WS vs app capacities, hit/miss/eviction, 2.0 s idle expiration, linear
 * VkImage reuse matching (width, height, format, pitch), unref & teardown.
 */
#include "mock_vk_device.h"
#include "core/gm_surface_display.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_impcache_t app_c, ws_c;
    gm_impcache_init(&app_c, &dev, false, 0u);
    gm_impcache_init(&ws_c, &dev, true, 0u);
    assert(app_c.cap == GM_IMPCACHE_APP_CAP);
    assert(ws_c.cap == GM_IMPCACHE_WS_CAP);

    /* Fill past app cap with unreferenced entries -> triggers LRU eviction. */
    const uint32_t total_ins = GM_IMPCACHE_APP_CAP + 8u;
    for (uint32_t i = 1u; i <= total_ins; ++i) {
        VkDeviceMemory m = VK_NULL_HANDLE;
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
        assert(vk.allocate_memory(dev.dev, &mai, NULL, &m) == VK_SUCCESS);
        VkImage img = VK_NULL_HANDLE;
        VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        assert(vk.create_image(dev.dev, &ici, NULL, &img) == VK_SUCCESS);

        gm_imp_key_t k = {
            .iosurface_id = i, .width = 128u, .height = 128u,
            .mtl_fmt = 80u, .bytes_per_row = 512u, .plane = 0u,
        };
        assert(gm_impcache_insert(&app_c, &k, m, img, NULL, NULL, (uint64_t)i * 1000ull));
        gm_impcache_unref(&app_c, m, (uint64_t)i * 1000ull);
    }
    assert(app_c.evictions >= 8u);

    /* Exact match lookup hits and increments refcnt; mismatched pitch misses. */
    gm_imp_key_t k_hit = { .iosurface_id = total_ins, .width = 128u, .height = 128u, .mtl_fmt = 80u, .bytes_per_row = 512u };
    VkDeviceMemory got_m = VK_NULL_HANDLE;
    VkImage got_i = VK_NULL_HANDLE;
    bool inited = false;
    const uint64_t t_lookup = (uint64_t)total_ins * 2000ull;
    assert(gm_impcache_lookup(&app_c, &k_hit, t_lookup, &got_m, &got_i, &inited));
    assert(got_m != VK_NULL_HANDLE && got_i != VK_NULL_HANDLE);

    gm_imp_key_t k_pitch_miss = k_hit;
    k_pitch_miss.bytes_per_row = 1024u;
    assert(!gm_impcache_lookup(&app_c, &k_pitch_miss, t_lookup, &got_m, &got_i, &inited));

    /* Referenced entry is NOT evicted by idle timer until unref'd. */
    uint32_t ev1 = gm_impcache_evict_idle(&app_c, t_lookup + GM_IMPCACHE_IDLE_NS + 10ull);
    assert(ev1 == app_c.cap - 1u);
    gm_impcache_unref(&app_c, got_m, t_lookup);
    assert(gm_impcache_evict_idle(&app_c, t_lookup + GM_IMPCACHE_IDLE_NS + 10ull) == 1u);

    gm_impcache_destroy(&ws_c);
    gm_impcache_destroy(&app_c);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
    printf("PASS test-impcache\n");
    return 0;
}
