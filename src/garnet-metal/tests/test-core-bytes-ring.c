/*
 * test-core-bytes-ring.c - Linux ASan+UBSan behavioral test suite for
 * core/gm_bytes_ring.{h,c}: 256-byte alignment, multi-chunk exponential growth,
 * GPU-serial retirement and reuse with zero extra VkBuffer allocations,
 * large-payload (> 4096 B) fail-closed fallback, tag_dtor cleanup, OOM handling,
 * and zero Vulkan handle leaks.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_bytes_ring.h"

static _Atomic uint32_t g_tag_dtor_calls = 0u;

static void test_tag_dtor(void *tag) {
    assert(tag != NULL);
    free(tag);
    atomic_fetch_add(&g_tag_dtor_calls, 1u);
}

static void test_alignment_growth_and_serial_reuse(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_memory_pool_t mpool;
    gm_memory_pool_init(&mpool, &dev, 32ull << 20);

    gm_bytes_pool_t bpool;
    assert(gm_bytes_pool_init(&bpool, &dev, &mpool,
                              GM_BYTES_RING_DEFAULT_CHUNK_BYTES,
                              GM_BYTES_RING_DEFAULT_POOL_CAP) == 0);

    /* 1. CB #1: test 256-byte alignment across odd/edge sizes + exact payload copy. */
    gm_bytes_ring_t ring1;
    gm_bytes_ring_init(&ring1, &bpool);

    const uint64_t sizes[] = { 1u, 16u, 255u, 256u, 257u, 512u, 1023u, 4096u };
    uint8_t src[4096];
    uint64_t prev_end = 0ull;
    VkBuffer first_buf = VK_NULL_HANDLE;
    gm_bytes_chunk_t *first_chunk = NULL;

    for (size_t i = 0u; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        memset(src, (int)(0x30u + i), (size_t)sizes[i]);
        gm_bytes_slice_t sl;
        assert(gm_bytes_ring_alloc(&ring1, src, sizes[i], 0ull, &sl));
        assert(sl.vk_buf != VK_NULL_HANDLE);
        assert(sl.mapped != NULL);
        assert((sl.offset & (GM_BYTES_RING_ALIGN - 1u)) == 0ull);
        assert(sl.size == sizes[i]);
        assert(sl.aligned_size >= sizes[i]);
        assert((sl.aligned_size & (GM_BYTES_RING_ALIGN - 1u)) == 0ull);
        assert(memcmp(sl.mapped, src, (size_t)sizes[i]) == 0);
        if (first_buf == VK_NULL_HANDLE) {
            first_buf = sl.vk_buf;
            first_chunk = sl.chunk;
            first_chunk->user_tag = malloc(16u);
            assert(first_chunk->user_tag != NULL);
            first_chunk->tag_dtor = test_tag_dtor;
        } else {
            assert(sl.vk_buf == first_buf);
            assert(sl.offset == prev_end);
        }
        prev_end = sl.offset + sl.aligned_size;
    }
    assert(ring1.chunk_count == 1u);
    assert(atomic_load(&bpool.chunks_created) == 1ull);

    /* 2. Fail-closed fallback on length == 0, length > 4096, and null bytes. */
    gm_bytes_slice_t bad;
    assert(!gm_bytes_ring_alloc(&ring1, src, 0ull, 0ull, &bad));
    assert(!gm_bytes_ring_alloc(&ring1, NULL, 64ull, 0ull, &bad));
    uint8_t big[4097];
    memset(big, 0x77, sizeof(big));
    assert(!gm_bytes_ring_alloc(&ring1, big, sizeof(big), 0ull, &bad));
    assert(ring1.overflow_fallbacks >= 1ull);

    /* 3. Multi-chunk exponential overflow growth (64 KiB -> 128 KiB -> 256 KiB). */
    for (uint32_t i = 0u; i < 64u; ++i) {
        memset(src, (int)(i & 0xFFu), 4096u);
        gm_bytes_slice_t sl;
        assert(gm_bytes_ring_alloc(&ring1, src, 4096u, 0ull, &sl));
        assert((sl.offset & (GM_BYTES_RING_ALIGN - 1u)) == 0ull);
        assert(memcmp(sl.mapped, src, 4096u) == 0);
    }
    assert(ring1.chunk_count >= 3u);
    uint64_t created_after_cb1 = atomic_load(&bpool.chunks_created);
    assert(created_after_cb1 >= 3ull);

    /* 4. Retire CB #1 at GPU serial 10. Serial 9 MUST NOT reclaim chunks yet. */
    gm_bytes_ring_retire(&ring1, 10ull);
    assert(gm_bytes_pool_reap(&bpool, 9ull) == 0u);

    /* CB #2 at completed_serial == 9 must allocate a fresh chunk rather than reuse in-flight chunks. */
    gm_bytes_ring_t ring2;
    gm_bytes_ring_init(&ring2, &bpool);
    gm_bytes_slice_t s2;
    memset(src, 0x5Au, 256u);
    assert(gm_bytes_ring_alloc(&ring2, src, 256u, 9ull, &s2));
    assert(atomic_load(&bpool.chunks_created) == created_after_cb1 + 1ull);
    assert(atomic_load(&bpool.chunks_recycled) == 0ull);
    gm_bytes_ring_retire(&ring2, 11ull);

    /* 5. Once completed_serial reaches 11, CB #3 reuses pooled chunks with ZERO new vkCreateBuffer calls! */
    uint64_t created_before_cb3 = atomic_load(&bpool.chunks_created);
    gm_bytes_ring_t ring3;
    gm_bytes_ring_init(&ring3, &bpool);
    for (uint32_t i = 0u; i < 100u; ++i) {
        memset(src, (int)(0xA0u + (i & 0x1Fu)), 256u);
        gm_bytes_slice_t s3;
        assert(gm_bytes_ring_alloc(&ring3, src, 256u, 11ull, &s3));
        assert((s3.offset & (GM_BYTES_RING_ALIGN - 1u)) == 0ull);
        assert(memcmp(s3.mapped, src, 256u) == 0);
    }
    assert(atomic_load(&bpool.chunks_created) == created_before_cb3);
    assert(atomic_load(&bpool.chunks_recycled) >= 1ull);
    gm_bytes_ring_retire(&ring3, 12ull);

    /* 6. Tear down pool -> tag_dtor runs, zero Vulkan handle leaks. */
    atomic_store(&g_tag_dtor_calls, 0u);
    gm_bytes_pool_destroy(&bpool);
    assert(atomic_load(&g_tag_dtor_calls) == 1u);
    gm_memory_pool_destroy(&mpool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static VKAPI_ATTR VkResult VKAPI_CALL always_oom_alloc_mem(
    VkDevice d, const VkMemoryAllocateInfo *ai,
    const VkAllocationCallbacks *ac, VkDeviceMemory *out) {
    (void)d; (void)ai; (void)ac; (void)out;
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

static void test_oom_fallback_no_leaks(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t mpool;
    gm_memory_pool_init(&mpool, &dev, 8ull << 20);
    gm_bytes_pool_t bpool;
    assert(gm_bytes_pool_init(&bpool, &dev, &mpool, 64ull * 1024ull, 4ull << 20) == 0);

    dev.vk.allocate_memory = always_oom_alloc_mem;
    gm_bytes_ring_t ring;
    gm_bytes_ring_init(&ring, &bpool);
    uint8_t buf[128] = { 0x42 };
    gm_bytes_slice_t sl;
    assert(!gm_bytes_ring_alloc(&ring, buf, sizeof(buf), 0ull, &sl));
    assert(ring.overflow_fallbacks == 1ull);
    gm_bytes_ring_retire(&ring, 1ull);

    gm_bytes_pool_destroy(&bpool);
    gm_memory_pool_destroy(&mpool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_over_cap_retire_defers_vk_destroy_until_reap(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t mpool;
    gm_memory_pool_init(&mpool, &dev, 8ull << 20);

    /* Tight 64 KiB pool cap: multi-chunk CB exceeds cap when retired. */
    gm_bytes_pool_t bpool;
    assert(gm_bytes_pool_init(&bpool, &dev, &mpool, 64ull * 1024ull, 64ull * 1024ull) == 0);

    gm_bytes_ring_t ring;
    gm_bytes_ring_init(&ring, &bpool);
    uint8_t payload[4096];
    memset(payload, 0xCC, sizeof(payload));
    for (uint32_t i = 0u; i < 64u; ++i) {
        gm_bytes_slice_t sl;
        assert(gm_bytes_ring_alloc(&ring, payload, sizeof(payload), 0ull, &sl));
    }
    assert(ring.chunk_count >= 3u);
    uint32_t bufs_before_retire = mock_vk_live_count(&mv, 1u);
    assert(bufs_before_retire >= 3u);

    /* Retire at GPU serial 50 (in-flight): MUST NOT destroy any VkBuffer synchronously! */
    gm_bytes_ring_retire(&ring, 50ull);
    assert(atomic_load(&bpool.chunks_destroyed) == 0ull);
    assert(mock_vk_live_count(&mv, 1u) == bufs_before_retire);

    /* Reap at serial 49 (still in-flight): still 0 destroyed. */
    assert(gm_bytes_pool_reap(&bpool, 49ull) == 0u);
    assert(atomic_load(&bpool.chunks_destroyed) == 0ull);
    assert(mock_vk_live_count(&mv, 1u) == bufs_before_retire);

    /* Reap at serial 50 (GPU completed): excess chunks trimmed and VkBuffers destroyed now. */
    assert(gm_bytes_pool_reap(&bpool, 50ull) >= 3u);
    assert(atomic_load(&bpool.chunks_destroyed) >= 2ull);
    assert(bpool.cached_bytes <= bpool.max_cached_bytes);
    assert(mock_vk_live_count(&mv, 1u) < bufs_before_retire);

    gm_bytes_pool_destroy(&bpool);
    gm_memory_pool_destroy(&mpool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_alignment_growth_and_serial_reuse();
    test_oom_fallback_no_leaks();
    test_over_cap_retire_defers_vk_destroy_until_reap();
    printf("PASS test-core-bytes-ring\n");
    return 0;
}
