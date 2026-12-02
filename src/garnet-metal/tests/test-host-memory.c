/*
 * test-host-memory.c - Clean-room C11 behavioral tests for gm_memory_pool:
 * first-fit logical heap allocator (alloc/free/coalesce/maxAvailable/overflow),
 * slab sub-allocator (4 MiB VRAM / 1 MiB GTT / 256 KiB sub-max / 256 MiB recycle
 * cap / idle release / fence-gated retirement), NoCopy alignment & RO checks.
 */
#include "mock_vk_device.h"
#include "core/gm_memory_pool.h"

#include <assert.h>
#include <stdio.h>
#include <stdint.h>

static void test_logical_heap_allocator(void) {
    gm_heap_alloc_t ha;
    gm_heap_alloc_init(&ha, 65536ull);

    uint64_t off1 = 0, id1 = 0, off2 = 0, id2 = 0, off3 = 0, id3 = 0;
    assert(gm_heap_alloc_ext(&ha, 4096u, 4096u, 256u, &off1, &id1));
    assert(off1 == 0u);
    assert(gm_heap_alloc_ext(&ha, 8192u, 8192u, 4096u, &off2, &id2));
    assert(off2 == 4096u);
    assert(gm_heap_alloc_ext(&ha, 4096u, 4096u, 256u, &off3, &id3));
    assert(off3 == 12288u);

    /* Free middle span and verify exact placement reuse and overlap rejection. */
    assert(gm_heap_alloc_free(&ha, id2));
    uint64_t id_at = 0;
    assert(!gm_heap_alloc_at(&ha, 2048u, 4096u, 4096u, 256u, &id_at)); /* Overlaps id1 */
    assert(gm_heap_alloc_at(&ha, 4096u, 4096u, 4096u, 4096u, &id_at));
    assert(gm_heap_alloc_max_avail(&ha, 4096u) == 65536u - 16384u);

    /* Overflow & invalid alignment rejection. */
    uint64_t sz = 0, al = 0;
    assert(!gm_heap_query_extent(UINT64_MAX - 8u, 4096u, 4096u, 0, 1u, &sz, &al));
    assert(!gm_heap_alloc_ext(&ha, 1024u, 1024u, 300u, &off1, &id1)); /* Non-pow2 align */

    gm_heap_alloc_destroy(&ha);
}

static void test_slab_suballoc_recycle_and_nocopy(void) {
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
    gm_memory_pool_init(&pool, &dev, GM_POOL_RECYCLE_CAP_DEFAULT);

    int gtt_mt = gm_vk_find_mem_type(&dev.mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    assert(gtt_mt >= 0);

    /* Sub-allocate <= 256 KiB from 1 MiB GTT slab; verify vram_alloc_total stays 0. */
    gm_mem_alloc_t a1, a2;
    assert(gm_memory_pool_alloc(&pool, (uint32_t)gtt_mt, 64ull << 10, 256u, true, true, true, &a1) == VK_SUCCESS);
    assert(gm_memory_pool_alloc(&pool, (uint32_t)gtt_mt, 64ull << 10, 256u, true, true, true, &a2) == VK_SUCCESS);
    assert(a1.pooled && a2.pooled && a1.mem == a2.mem && a1.offset != a2.offset);
    assert(atomic_load(&pool.vram_alloc_total) == 0u);

    gm_memory_pool_free(&pool, &a1, 1u);
    gm_memory_pool_free(&pool, &a2, 1u);

    /* Idle release after serial completes and > 2.0 s passes frees empty slab cleanly. */
    gm_memory_pool_reap(&pool, 1u, mv.mock_clock_ns + GM_POOL_IDLE_RELEASE_NS + 1000ull);
    assert(mock_vk_live_count(&mv, 2u) == 0u);

    /* NoCopy alignment validation. */
    uint64_t aligned = 0u;
    assert(gm_nocopy_validate_import((const void *)(uintptr_t)0x10000u, 100u, 4096u, true, &aligned));
    assert(aligned == 4096u);
    assert(!gm_nocopy_validate_import((const void *)(uintptr_t)0x10004u, 100u, 4096u, false, &aligned));

    /* Purgeable state transitions (initial NonVolatile). */
    uint32_t ps = 0u;
    assert(gm_heap_set_purgeable(&ps, GM_PURGEABLE_VOLATILE) == GM_PURGEABLE_NON_VOLATILE);
    assert(gm_heap_set_purgeable(&ps, GM_PURGEABLE_KEEP_CURRENT) == GM_PURGEABLE_VOLATILE);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_logical_heap_allocator();
    test_slab_suballoc_recycle_and_nocopy();
    printf("PASS test-host-memory\n");
    return 0;
}
