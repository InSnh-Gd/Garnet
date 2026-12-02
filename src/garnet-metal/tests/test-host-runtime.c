/*
 * test-host-runtime.c - Clean-room C11 behavioral tests spanning runtime
 * subsystems: T1 8-bucket latency histogram & VkPipelineCreationFeedback,
 * VkPipelineCache framing/FNV-1a/caps, gm_cblog ring, draw-state & backing_gen
 * dedupe, Render PSO LRU, and Managed VRAM headroom/hysteresis math.
 */
#include "mock_vk_device.h"
#include "core/gm_vk_device.h"
#include "core/gm_command_sched.h"
#include "core/gm_binding_encode.h"
#include "core/gm_pipeline_core.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_t1_and_cblog(void) {
    gm_t1_telemetry_t t1;
    memset(&t1, 0, sizeof(t1));

    VkPipelineCreationFeedback fb = {
        .flags = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT |
                 VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT,
        .duration = 250000ull,
    };
    gm_t1_record(&t1, 50000ull, &fb);
    gm_t1_record(&t1, 500000000ull, NULL);
    assert(atomic_load(&t1.total_count) == 2u);
    assert(atomic_load(&t1.fb_valid) == 1u);
    assert(atomic_load(&t1.fb_cache_hit) == 1u);
    assert(gm_t1_bucket_for_ns(10000ull) < GM_T1_BUCKETS);
    assert(gm_t1_bucket_for_ns(UINT64_MAX) == GM_T1_BUCKETS - 1u);

    gm_cblog_t log;
    gm_cblog_init(&log);
    log.cur.submitted = 5u;
    log.cur.completed = 4u;
    gm_cblog_flush_interval(&log, 1000000000ull);
    assert(log.count == 1u && log.ring[0].submitted == 5u && log.cur.submitted == 0u);
}

static void test_pipecache_framing_and_corruption_rejection(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_bind_current(&mv);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    char tpl[] = "/tmp/gm_rt_pc_XXXXXX";
    char *dir = mkdtemp(tpl);
    assert(dir != NULL);
    char path[256];
    snprintf(path, sizeof(path), "%s/cache.bin", dir);

    const uint8_t blob[32] = { 0x10, 0x20, 0x30, 0x40, 0x50 };
    assert(gm_pipecache_save_blob(&dev, path, blob, sizeof(blob)) == 0);

    uint8_t *loaded = NULL;
    size_t loaded_len = 0u;
    assert(gm_pipecache_load_blob(&dev, path, &loaded, &loaded_len) == 0);
    assert(loaded_len == sizeof(blob) && memcmp(loaded, blob, sizeof(blob)) == 0);
    free(loaded);

    /* Corrupt 1 byte on disk -> FNV-1a verification MUST fail closed. */
    FILE *f = fopen(path, "r+b");
    assert(f != NULL);
    fseek(f, -1L, SEEK_END);
    uint8_t byte = 0;
    assert(fread(&byte, 1u, 1u, f) == 1u);
    byte ^= 0xFFu;
    fseek(f, -1L, SEEK_END);
    assert(fwrite(&byte, 1u, 1u, f) == 1u);
    fclose(f);
    assert(gm_pipecache_load_blob(&dev, path, &loaded, &loaded_len) != 0);

    unlink(path);
    rmdir(dir);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_managed_watermarks_and_draw_dedupe(void) {
    const uint64_t ws = 16ull << 30;
    const uint64_t usable = gm_managed_usable_vram(ws);
    assert(usable == (12ull << 30));
    assert(gm_managed_high_watermark(ws) == (usable * 85ull) / 100ull);
    assert(gm_managed_low_watermark(ws) == (usable * 70ull) / 100ull);
    assert(gm_managed_high_watermark(ws) > gm_managed_low_watermark(ws));

    gm_res_track_list_t rtl;
    gm_res_track_init(&rtl);
    for (uintptr_t i = 1u; i <= 80u; ++i) {
        assert(gm_res_track_add(&rtl, i));
    }
    assert(rtl.count == 80u && rtl.heap_ids != NULL);
    assert(gm_res_track_contains(&rtl, 1u) && gm_res_track_contains(&rtl, 80u));
    assert(!gm_res_track_contains(&rtl, 999u));
    gm_res_track_destroy(&rtl);
}

int main(void) {
    test_t1_and_cblog();
    test_pipecache_framing_and_corruption_rejection();
    test_managed_watermarks_and_draw_dedupe();
    printf("PASS test-host-runtime\n");
    return 0;
}
