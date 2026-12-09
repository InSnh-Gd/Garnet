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
#include "garnet_managed_dirty.h"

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

static bool on_vs_shadow_flush_ok(void *ctx, const gm_vram_surf_entry_t *e) {
    flush_ctx_t *fc = (flush_ctx_t *)ctx;
    fc->flushed_count++;
    fc->last_sid = e->iosurface_id;
    return true;
}

static bool on_vs_shadow_flush_noop(void *ctx, const gm_vram_surf_entry_t *e) {
    (void)ctx;
    (void)e;
    return false;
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

typedef struct {
    mock_vk_state_t *mock;
    uint32_t         releases;
    uint32_t         live_at_release;
} test_imp_owner_t;

static void test_imp_release_owner(void *ctx) {
    test_imp_owner_t *o = (test_imp_owner_t *)ctx;
    o->releases++;
    o->live_at_release = mock_vk_live_count(o->mock, 0u);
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

    const uint32_t live_before = mock_vk_live_count(&mock, 0u);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
    assert(vk.allocate_memory(vkd.dev, &mai, NULL, &mem) == VK_SUCCESS);
    VkImage img = VK_NULL_HANDLE;
    VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);
    assert(mock_vk_live_count(&mock, 0u) == live_before + 2u);

    gm_imp_key_t k = { .iosurface_id = 77u, .width = 64u, .height = 64u, .mtl_fmt = 80u, .bytes_per_row = 256u, .host_base = 0x10000u };
    /* Host-pointer cache entries must supply an owned backing reference. */
    assert(!gm_impcache_insert(&ic, &k, mem, img, NULL, NULL, 1000u));
    test_imp_owner_t owner = { .mock = &mock };
    assert(!gm_impcache_insert(&ic, &k, mem, img, &owner, NULL, 1000u));
    assert(gm_impcache_insert(&ic, &k, mem, img, &owner, test_imp_release_owner, 1000u));

    VkDeviceMemory got_mem = VK_NULL_HANDLE;
    VkImage got_img = VK_NULL_HANDLE;
    bool inited = false;
    /* Different host_base for same IOSurface ID must miss! */
    gm_imp_key_t k_diff = k;
    k_diff.host_base = 0x20000u;
    assert(!gm_impcache_lookup(&ic, &k_diff, 2000u, &got_mem, &got_img, &inited));

    assert(gm_impcache_lookup(&ic, &k, 2000u, &got_mem, &got_img, &inited));
    assert(got_mem == mem && got_img == img && !inited);
    gm_impcache_mark_inited(&ic, mem);
    assert(gm_impcache_lookup(&ic, &k, 2000u, &got_mem, &got_img, &inited));
    assert(got_mem == mem && got_img == img && inited);
    gm_impcache_unref(&ic, mem, 2000u);

    gm_impcache_unref(&ic, mem, 2000u);
    gm_impcache_unref(&ic, mem, 2000u);
    assert(owner.releases == 0u);
    assert(gm_impcache_evict_idle(&ic, 2000u + GM_IMPCACHE_IDLE_NS + 1u) == 1u);
    /* Image and Vulkan memory must be torn down before releasing host backing ownership. */
    assert(owner.releases == 1u);
    assert(owner.live_at_release == live_before);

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

typedef struct {
    gm_vk_device_t *vkd;
    bool            active;
    uint32_t        sid;
    uint32_t        bo_handle;
    uint64_t        bo_size;
    uint64_t        seed;
    uint64_t        generation;
    uint64_t        fence_token;
    uint64_t        fence_value;
    uint64_t        bind_fence_token; /* optional override to verify atomic 64 B bind > stale query */
    uint64_t        bind_fence_value;
    uint32_t        pitch_bytes;
    uint64_t        last_submit_ns;
    uint32_t        dram_coherent;
    uint32_t        last_bind_flags;
    uint64_t        last_bind_host_va;
    uint32_t        last_import_bpr;
    uint32_t        bind_delay_us;
    uint32_t        query_calls;
    uint32_t        bind_calls;
    uint32_t        unbind_calls;
    uint32_t        dram_sync_calls;
    uint32_t        import_calls;
    uint32_t        release_calls;
} mock_shadow_ctx_t;

static int mock_shadow_seed_cb(void *ctx,
                               const struct garnet_iosurf_shadow_seed_in *in,
                               struct garnet_iosurf_shadow_seed_out *out) {
    mock_shadow_ctx_t *m = (mock_shadow_ctx_t *)ctx;
    memset(out, 0, sizeof(*out));
    if (!m->active || in->iosurface_id != m->sid) {
        out->status = GARNET_SHADOW_ERR_NOT_FOUND;
        return (int)GARNET_SHADOW_ERR_NOT_FOUND;
    }
    if (in->flags == GARNET_SHADOW_SEED_F_QUERY) {
        __atomic_fetch_add(&m->query_calls, 1u, __ATOMIC_RELAXED);
    } else if (in->flags == GARNET_SHADOW_SEED_F_DRAM_SYNCED) {
        __atomic_fetch_add(&m->dram_sync_calls, 1u, __ATOMIC_RELAXED);
        m->dram_coherent = 1u;
    }
    out->shadow_seed = m->seed;
    out->last_submit_ns = m->last_submit_ns;
    out->dram_coherent = m->dram_coherent;
    out->fence_export_token = __atomic_load_n(&m->fence_token, __ATOMIC_ACQUIRE);
    out->fence_timeline_value = __atomic_load_n(&m->fence_value, __ATOMIC_ACQUIRE);
    out->status = GARNET_SHADOW_OK;
    return 0;
}

static int mock_shadow_bind_cb(void *ctx,
                               const struct garnet_iosurf_shadow_bind_in *in,
                               gm_shadow_bind_out_v2_t *out) {
    mock_shadow_ctx_t *m = (mock_shadow_ctx_t *)ctx;
    memset(out, 0, sizeof(*out));
    if (in->flags == GARNET_SHADOW_F_UNBIND) {
        __atomic_fetch_add(&m->unbind_calls, 1u, __ATOMIC_RELAXED);
        out->status = GARNET_SHADOW_OK;
        return 0;
    }
    const bool ok_role = (in->flags == GARNET_SHADOW_F_CONSUMER_WS) ||
                         (in->flags == GARNET_SHADOW_F_CONSUMER && in->host_va != 0ull && in->alloc_size >= 4096ull);
    if (!m->active || in->iosurface_id != m->sid || !ok_role) {
        out->status = GARNET_SHADOW_ERR_NOT_FOUND;
        return (int)GARNET_SHADOW_ERR_NOT_FOUND;
    }
    if (m->bind_delay_us > 0u) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)m->bind_delay_us * 1000L };
        nanosleep(&ts, NULL);
    }
    __atomic_fetch_add(&m->bind_calls, 1u, __ATOMIC_RELAXED);
    m->last_bind_flags = in->flags;
    m->last_bind_host_va = in->host_va;
    out->bo_handle = m->bo_handle;
    out->bo_size = m->bo_size;
    out->shadow_seed = m->seed;
    out->generation = m->generation;
    out->fence_export_token = m->bind_fence_token ? m->bind_fence_token : m->fence_token;
    out->fence_timeline_value = m->bind_fence_value ? m->bind_fence_value : m->fence_value;
    if (m->bind_fence_token) __atomic_store_n(&m->fence_token, m->bind_fence_token, __ATOMIC_RELEASE);
    if (m->bind_fence_value) __atomic_store_n(&m->fence_value, m->bind_fence_value, __ATOMIC_RELEASE);
    out->last_submit_ns = m->last_submit_ns;
    out->pitch_bytes = m->pitch_bytes;
    out->dram_coherent = m->dram_coherent;
    out->status = GARNET_SHADOW_OK;
    return 0;
}

static VkResult mock_shadow_import_cb(void *ctx,
                                      uint32_t bo_handle,
                                      uint64_t bo_size,
                                      uint32_t width,
                                      uint32_t height,
                                      uint32_t mtl_fmt,
                                      uint32_t expected_bytes_per_row,
                                      VkImage *out_img) {
    (void)bo_handle;
    (void)bo_size;
    (void)mtl_fmt;
    mock_shadow_ctx_t *m = (mock_shadow_ctx_t *)ctx;
    __atomic_fetch_add(&m->import_calls, 1u, __ATOMIC_RELAXED);
    m->last_import_bpr = expected_bytes_per_row;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .extent = { width, height, 1u },
    };
    return m->vkd->vk.create_image(m->vkd->dev, &ici, NULL, out_img);
}

static void mock_shadow_release_cb(void *ctx, uint32_t bo_handle, VkImage img) {
    (void)bo_handle;
    mock_shadow_ctx_t *m = (mock_shadow_ctx_t *)ctx;
    m->release_calls++;
    if (img != VK_NULL_HANDLE) {
        m->vkd->vk.destroy_image(m->vkd->dev, img, NULL);
    }
}

static void test_ws_shadow_consumer_quiescence_and_capture(void) {
    /* 1. Opt-in gating: strictly default OFF unless explicitly enabled for WindowServer. */
    assert(!gm_vs_shadow_consumer_enabled(true, false, NULL, NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled(true, false, "auto", NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled(true, false, "iosurface", "0", NULL));
    assert(!gm_vs_shadow_consumer_enabled(false, false, "vram-shadow", "1", NULL));
    assert(!gm_vs_shadow_consumer_enabled(true, true, "vram-shadow", "1", NULL));
    assert(!gm_vs_shadow_consumer_enabled(true, false, "vram-shadow", "1", "1"));
    assert(gm_vs_shadow_consumer_enabled(true, false, "vram-shadow", NULL, NULL));
    assert(gm_vs_shadow_consumer_enabled(true, false, NULL, "1", NULL));
    assert(gm_vs_force_dram_sync_active("1"));
    assert(!gm_vs_force_dram_sync_active("0"));
    assert(!gm_vs_force_dram_sync_active(NULL));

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
    /* Default OFF immediately after gm_vs_cache_init. */
    assert(!vc.shadow_consumer_enabled);

    mock_shadow_ctx_t sctx = {
        .vkd = &vkd,
        .active = true,
        .sid = 501u,
        .bo_handle = 0x40000010u,
        .bo_size = 8ull << 20,
        .seed = 1ull,
        .last_submit_ns = 100000000ull,
        .dram_coherent = 0u,
    };
    gm_vs_shadow_ops_t sops = {
        .ctx = &sctx,
        .shadow_seed = mock_shadow_seed_cb,
        .shadow_bind = mock_shadow_bind_cb,
        .import_shadow_bo = mock_shadow_import_cb,
        .release_shadow_img = mock_shadow_release_cb,
    };

    /* With shadow consumer still OFF, try_bind_shadow falls back cleanly. */
    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull, seed = 0ull;
    assert(gm_vs_cache_try_bind_shadow(&vc, 501u, 1920u, 1080u, 80u,
                                       "WindowServerComposite", 105000000ull,
                                       &img, &vs_id, &seed) == VK_ERROR_FEATURE_NOT_PRESENT);

    /* Enable explicit opt-in WindowServer shadow consumer. */
    gm_vs_cache_configure_shadow(&vc, true, false, &sops);
    assert(vc.shadow_consumer_enabled);

    /* First bind queries seed, binds CONSUMER_WS, imports read-only VkImage. */
    assert(gm_vs_cache_try_bind_shadow(&vc, 501u, 1920u, 1080u, 80u,
                                       "WindowServerComposite", 105000000ull,
                                       &img, &vs_id, &seed) == VK_SUCCESS);
    assert(img != VK_NULL_HANDLE && vs_id != 0ull && seed == 1ull);
    assert(sctx.query_calls == 1u && sctx.bind_calls == 1u && sctx.import_calls == 1u);
    VkImage first_img = img;

    /* Second bind with unchanged seed hits cache without re-binding or re-importing. */
    assert(gm_vs_cache_try_bind_shadow(&vc, 501u, 1920u, 1080u, 80u,
                                       "WindowServerComposite", 106000000ull,
                                       &img, &vs_id, &seed) == VK_SUCCESS);
    assert(img == first_img && seed == 1ull);
    assert(vc.shadow_hits == 1u && sctx.bind_calls == 1u && sctx.import_calls == 1u);
    gm_vs_cache_put(&vc, vs_id);
    gm_vs_cache_put(&vc, vs_id);

    /* Producer bumps seed (same BO handle) -> rebinds shadow_seed without re-importing VkImage. */
    sctx.seed = 2ull;
    sctx.last_submit_ns = 120000000ull;
    assert(gm_vs_cache_try_bind_shadow(&vc, 501u, 1920u, 1080u, 80u,
                                       "WindowServerComposite", 121000000ull,
                                       &img, &vs_id, &seed) == VK_SUCCESS);
    assert(img == first_img && seed == 2ull);
    assert(sctx.bind_calls == 2u && sctx.import_calls == 1u);
    gm_vs_cache_put(&vc, vs_id);

    /* Producer resizes (new BO handle) -> re-imports VkImage and releases old unreferenced image cleanly. */
    sctx.seed = 3ull;
    sctx.bo_handle = 0x40000020u;
    sctx.last_submit_ns = 130000000ull;
    assert(gm_vs_cache_try_bind_shadow(&vc, 501u, 1920u, 1080u, 80u,
                                       "WindowServerComposite", 131000000ull,
                                       &img, &vs_id, &seed) == VK_SUCCESS);
    assert(img != VK_NULL_HANDLE && img != first_img && seed == 3ull);
    assert(sctx.import_calls == 2u && sctx.release_calls == 1u);
    gm_vs_cache_put(&vc, vs_id);

    /* Guardrail #4: 50 ms quiescence prevents flush during active WindowServer compositing. */
    gm_vs_cache_note_submit(&vc, 140000000ull);
    flush_ctx_t fc = { 0 };
    assert(gm_vs_cache_flush_shadow_idle(&vc, 140000000ull + 49999999ull,
                                         false, on_vs_shadow_flush_ok, &fc) == 0u);
    assert(fc.flushed_count == 0u && vc.shadow_quiesce_deferrals >= 1u && sctx.dram_sync_calls == 0u);

    /* Honest coherence guard: NULL or false-returning no-op flush_cb NEVER sends DRAM_SYNCED
     * or falsely marks shadow_dram_coherent = true. */
    assert(gm_vs_cache_flush_shadow_idle(&vc, 140000000ull + GM_VS_IDLE_FLUSH_NS,
                                         false, NULL, NULL) == 0u);
    assert(sctx.dram_sync_calls == 0u && sctx.dram_coherent == 0u);
    assert(gm_vs_cache_flush_shadow_idle(&vc, 140000000ull + GM_VS_IDLE_FLUSH_NS,
                                         false, on_vs_shadow_flush_noop, &fc) == 0u);
    assert(fc.flushed_count == 0u && sctx.dram_sync_calls == 0u && sctx.dram_coherent == 0u);

    /* Once lastSubmitNs + 50 ms elapses and real writeback succeeds, DRAM_SYNCED is signaled. */
    assert(gm_vs_cache_flush_shadow_idle(&vc, 140000000ull + GM_VS_IDLE_FLUSH_NS,
                                         false, on_vs_shadow_flush_ok, &fc) == 1u);
    assert(fc.flushed_count == 1u && fc.last_sid == 501u && sctx.dram_sync_calls == 1u &&
           sctx.dram_coherent == 1u);

    /* Guardrail #4: New frame followed by active SCStream capture immediately flushes & falls back to DRAM. */
    sctx.seed = 4ull;
    sctx.dram_coherent = 0u;
    sctx.last_submit_ns = 250000000ull;
    assert(gm_vs_cache_try_bind_shadow(&vc, 501u, 1920u, 1080u, 80u,
                                       "WindowServerComposite", 251000000ull,
                                       &img, &vs_id, &seed) == VK_SUCCESS);
    gm_vs_cache_put(&vc, vs_id);
    gm_vs_cache_note_submit(&vc, 252000000ull);
    assert(gm_vs_cache_flush_shadow_idle(&vc, 253000000ull, true, on_vs_shadow_flush_ok, &fc) == 1u);
    assert(fc.flushed_count == 2u && sctx.dram_sync_calls == 2u);

    /* Capture caller trying to bind shadow is immediately excluded & unbound -> DRAM IOSurface path. */
    assert(gm_vs_cache_try_bind_shadow(&vc, 501u, 1920u, 1080u, 80u,
                                       "SCStreamFrameCapture", 254000000ull,
                                       &img, &vs_id, &seed) == VK_ERROR_NOT_PERMITTED_KHR);
    assert(img == VK_NULL_HANDLE && vc.capture_exclusions == 1u && sctx.unbind_calls == 1u &&
           sctx.release_calls == 2u);

    /* Non-shadow surface (unknown sid) falls back cleanly to DRAM path. */
    assert(gm_vs_cache_try_bind_shadow(&vc, 999u, 1920u, 1080u, 80u,
                                       "WindowServerComposite", 260000000ull,
                                       &img, &vs_id, &seed) == VK_ERROR_FEATURE_NOT_PRESENT);

    /* GARNET_WSI_FORCE_DRAM_SYNC=1 forces immediate DRAM fallback even for non-capture callers. */
    gm_vs_cache_configure_shadow(&vc, true, true, &sops);
    assert(!vc.shadow_consumer_enabled && vc.shadow_force_dram_sync);
    assert(gm_vs_cache_try_bind_shadow(&vc, 501u, 1920u, 1080u, 80u,
                                       "WindowServerComposite", 261000000ull,
                                       &img, &vs_id, &seed) == VK_ERROR_NOT_PERMITTED_KHR);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_vk_device_t *vkd;
    uint32_t        calls;
    bool            fail_flush;
} vs_flush_rank_ctx_t;

static void vs_flush_acquires_queue_mu_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    vs_flush_rank_ctx_t *fc = (vs_flush_rank_ctx_t *)ctx;
    assert(e != NULL && e->dirty_for_ios);
    /* Acquiring Rank 2 queue_mu inside flush_cb would ABORT if surface_mu (Rank 3) were held! */
    gm_mutex_lock(&fc->vkd->queue_mu);
    fc->calls++;
    gm_mutex_unlock(&fc->vkd->queue_mu);
}

static bool vs_pressure_flush_acquires_queue_mu_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    vs_flush_rank_ctx_t *fc = (vs_flush_rank_ctx_t *)ctx;
    assert(e != NULL && e->dirty_for_ios);
    gm_mutex_lock(&fc->vkd->queue_mu);
    fc->calls++;
    const bool ok = !fc->fail_flush;
    gm_mutex_unlock(&fc->vkd->queue_mu);
    return ok;
}

static void test_v021_vs_cache_refcnt_eviction_and_unlock_flush(void) {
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

    /* Observe 64 surfaces, pinning entry #1 (refcnt > 0) and releasing all others via put(). */
    uint64_t pinned_id = 0ull;
    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    for (uint32_t sid = 1u; sid <= 64u; ++sid) {
        assert(gm_vs_cache_observe_and_bind(&vc, sid, 512u, 512u, 80u, "WS", sid * 1000ull, &img, &vs_id) == VK_INCOMPLETE);
        assert(gm_vs_cache_observe_and_bind(&vc, sid, 512u, 512u, 80u, "WS", sid * 1000ull + 10ull, &img, &vs_id) == VK_SUCCESS);
        assert(vs_id != 0ull && img != VK_NULL_HANDLE);
        if (sid == 1u) {
            pinned_id = vs_id;
            gm_vs_cache_mark_dirty(&vc, vs_id, 100000ull);
        } else {
            gm_vs_cache_put(&vc, vs_id);
        }
    }

    /* Flush idle MUST invoke callback OUTSIDE surface_mu (proven by locking Rank 2 queue_mu!). */
    vs_flush_rank_ctx_t fctx = { .vkd = &vkd, .calls = 0u };
    uint32_t nf = gm_vs_cache_flush_idle(&vc, 100000ull + GM_VS_IDLE_FLUSH_NS + 1ull,
                                         vs_flush_acquires_queue_mu_cb, &fctx);
    assert(nf == 1u && fctx.calls == 1u);

    /* 65th surface MUST evict an unreferenced (refcnt==0) entry, NEVER the pinned refcnt>0 entry #1! */
    assert(gm_vs_cache_observe_and_bind(&vc, 65u, 512u, 512u, 80u, "WS", 200000ull, &img, &vs_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 65u, 512u, 512u, 80u, "WS", 200010ull, &img, &vs_id) == VK_SUCCESS);
    assert(vs_id != 0ull && img != VK_NULL_HANDLE);
    gm_vs_cache_put(&vc, vs_id);
    /* Pinned surface #1 is still present. */
    bool found_pinned = false;
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc.entries[i].occupied && vc.entries[i].vs_id == pinned_id) found_pinned = true;
    }
    assert(found_pinned);
    gm_vs_cache_put(&vc, pinned_id);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_abi20_multi_consumer_shadow_and_pressure(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 0u);

    /* Non-WindowServer app process using ABI 2.0 multi-consumer shadow. */
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, false, false);
    assert(!vc.enabled && !vc.is_ws);

    mock_shadow_ctx_t sctx = {
        .vkd = &vkd,
        .active = true,
        .sid = 707u,
        .bo_handle = 0x40000033u,
        .bo_size = 4ull << 20,
        .seed = 10ull,
        .generation = 1ull,
        .fence_token = UINT64_C(0x1122334455667788),
        .fence_value = 99ull,
    };
    gm_vs_shadow_ops_t sops = {
        .ctx = &sctx,
        .shadow_seed = mock_shadow_seed_cb,
        .shadow_bind = mock_shadow_bind_cb,
        .import_shadow_bo = mock_shadow_import_cb,
        .release_shadow_img = mock_shadow_release_cb,
    };
    gm_vs_cache_configure_shadow_v2(&vc, true, true, false, &sops);
    assert(vc.shadow_consumer_enabled && vc.shadow_multi_consumer);

    /* Missing page-ownership proof (host_va == 0) is rejected fail-closed. */
    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull, seed = 0ull, ftok = 0ull, fval = 0ull;
    assert(gm_vs_cache_try_bind_shadow_ex(&vc, 707u, 1280u, 720u, 80u,
                                          0ull, 0ull, "AppConsumer", 1000ull,
                                          &img, &vs_id, &seed, &ftok, &fval) == VK_ERROR_NOT_PERMITTED_KHR);

    /* Valid 4 KiB-aligned page proof binds with GARNET_SHADOW_F_CONSUMER and returns fence metadata. */
    assert(gm_vs_cache_try_bind_shadow_ex(&vc, 707u, 1280u, 720u, 80u,
                                          0x100000ull, 4ull << 20, "AppConsumer", 2000ull,
                                          &img, &vs_id, &seed, &ftok, &fval) == VK_SUCCESS);
    assert(img != VK_NULL_HANDLE && seed == 10ull);
    assert(sctx.last_bind_flags == GARNET_SHADOW_F_CONSUMER && sctx.last_bind_host_va == 0x100000ull);
    assert(ftok == UINT64_C(0x1122334455667788) && fval == 99ull);
    gm_vs_cache_put(&vc, vs_id);

    /* Generation change forces fresh import even when bo_handle is reused. */
    sctx.seed = 11ull;
    sctx.generation = 2ull;
    VkImage img2 = VK_NULL_HANDLE;
    assert(gm_vs_cache_try_bind_shadow_ex(&vc, 707u, 1280u, 720u, 80u,
                                          0x100000ull, 4ull << 20, "AppConsumer", 3000ull,
                                          &img2, &vs_id, &seed, &ftok, &fval) == VK_SUCCESS);
    assert(img2 != VK_NULL_HANDLE && img2 != img && sctx.import_calls == 2u && sctx.release_calls == 1u);
    gm_vs_cache_put(&vc, vs_id);

    /* CRITICAL VRAM pressure suppresses shadow bind and evicts active shadow entry. */
    gm_vs_cache_set_vram_pressure(&vc, 2u);
    assert(gm_vs_cache_try_bind_shadow_ex(&vc, 707u, 1280u, 720u, 80u,
                                          0x100000ull, 4ull << 20, "AppConsumer", 4000ull,
                                          &img, &vs_id, &seed, &ftok, &fval) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(sctx.unbind_calls == 1u && sctx.release_calls == 2u);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void count_flush_one_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    uint32_t *n = (uint32_t *)ctx;
    if (n && e && e->opt_img != VK_NULL_HANDLE) (*n)++;
}

static void test_class1_display_vram_bind_and_layout(void) {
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
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);

    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    VkImage img1 = VK_NULL_HANDLE, img2 = VK_NULL_HANDLE;
    uint64_t vs1 = 0ull, vs2 = 0ull;
    bool is_new = false;
    VkImageLayout lay = VK_IMAGE_LAYOUT_GENERAL;

    /* First wrap admits immediately (no 2-write delay) and marks is_new = true. */
    assert(gm_vs_cache_bind_display(&vc, 909u, 3840u, 2160u, 80u, 1000ull,
                                    &img1, &vs1, &is_new, &lay) == VK_SUCCESS);
    assert(img1 != VK_NULL_HANDLE && vs1 != 0ull && is_new && lay == VK_IMAGE_LAYOUT_UNDEFINED);

    gm_vs_cache_set_layout(&vc, vs1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(gm_vs_cache_get_layout(&vc, vs1) == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    gm_vs_cache_set_seed(&vc, vs1, 42u, true, 2000ull);
    assert(gm_vs_cache_seed_matches(&vc, vs1, 42u));
    assert(!gm_vs_cache_seed_matches(&vc, vs1, 43u));
    gm_vs_cache_put(&vc, vs1);

    /* Lookup-only hit for read-only WS wrap finds the resident VRAM image + live layout/seed. */
    VkImage imgRo = VK_NULL_HANDLE;
    uint64_t vsRo = 0ull;
    VkImageLayout layRo = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t seedRo = 0u;
    bool seedValidRo = false;
    assert(gm_vs_cache_lookup_existing(&vc, 909u, 3840u, 2160u, 80u,
                                       &imgRo, &vsRo, &layRo, &seedRo, &seedValidRo));
    assert(imgRo == img1 && vsRo == vs1 && layRo == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
           seedValidRo && seedRo == 42u);
    assert(!gm_vs_cache_lookup_existing(&vc, 910u, 3840u, 2160u, 80u,
                                        &imgRo, &vsRo, &layRo, &seedRo, &seedValidRo));
    gm_vs_cache_put(&vc, vsRo);

    /* Re-wrap returns the exact same persistent VkImage and preserved layout. */
    assert(gm_vs_cache_bind_display(&vc, 909u, 3840u, 2160u, 80u, 3000ull,
                                    &img2, &vs2, &is_new, &lay) == VK_SUCCESS);
    assert(img2 == img1 && vs2 == vs1 && !is_new && lay == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    uint32_t flushed = 0u;
    assert(gm_vs_cache_flush_one(&vc, vs2, count_flush_one_cb, &flushed));
    assert(flushed == 1u);
    gm_vs_cache_put(&vc, vs2);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_vram_surf_cache_t *vc;
    mock_vk_state_t      *mock;
    pthread_barrier_t    *barrier;
    uint32_t              sid;
    uint32_t              width;
    uint32_t              height;
    VkResult              rc;
    VkImage               img;
    uint64_t              vs_id;
    uint64_t              seed;
    uint64_t              ftok;
    uint64_t              fval;
} concurrent_bind_arg_t;

static void *concurrent_shadow_bind_thread(void *arg) {
    concurrent_bind_arg_t *a = (concurrent_bind_arg_t *)arg;
    mock_vk_bind_current(a->mock);
    pthread_barrier_wait(a->barrier);
    a->rc = gm_vs_cache_try_bind_shadow_ex(a->vc, a->sid, a->width, a->height, 80u,
                                           0ull, 0ull, "WindowServerComposite", 5000000ull,
                                           &a->img, &a->vs_id, &a->seed, &a->ftok, &a->fval);
    return NULL;
}

static void test_fullbar_default_on_atomic_bind_pitch_and_concurrent_miss(void) {
    /* 1. Full-BAR WindowServer default-ON gate + opt-outs + Small-BAR/non-WS fail-closed. */
    assert(gm_vs_shadow_consumer_enabled_v2(true, false, true, true, true, NULL, NULL, NULL, NULL));
    assert(gm_vs_shadow_consumer_enabled_v2(true, false, true, true, true, "vram-shadow", NULL, "1", "0"));
    assert(!gm_vs_shadow_consumer_enabled_v2(false, false, true, true, true, NULL, NULL, NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, true, true, true, true, NULL, NULL, NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, false, false, true, true, NULL, NULL, NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, false, true, false, true, NULL, NULL, NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, false, true, true, false, NULL, NULL, NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, false, true, true, true, "iosurface", NULL, NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, false, true, true, true, "metal", NULL, NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, false, true, true, true, NULL, "0", NULL, NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, false, true, true, true, NULL, NULL, "0", NULL));
    assert(!gm_vs_shadow_consumer_enabled_v2(true, false, true, true, true, NULL, NULL, NULL, "1"));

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

    /* 2. Atomic 64 B SHADOW_BIND metadata supersedes stale QUERY fields and propagates
     *    canonical 256B-aligned linear row pitch (e.g. 1000px BGRA -> 4096 B) to import_shadow_bo. */
    mock_shadow_ctx_t sctx = {
        .vkd = &vkd,
        .active = true,
        .sid = 888u,
        .bo_handle = 0x50000010u,
        .bo_size = 4096ull * 800ull,
        .seed = 5ull,
        .generation = 1ull,
        .fence_token = UINT64_C(0x1111),
        .fence_value = 10ull,
        .bind_fence_token = UINT64_C(0x2222),
        .bind_fence_value = 42ull,
        .pitch_bytes = 4096u,
        .last_submit_ns = 9000000ull,
        .dram_coherent = 0u,
        .bind_delay_us = 20000u,
    };
    gm_vs_shadow_ops_t sops = {
        .ctx = &sctx,
        .shadow_seed = mock_shadow_seed_cb,
        .shadow_bind = mock_shadow_bind_cb,
        .import_shadow_bo = mock_shadow_import_cb,
        .release_shadow_img = mock_shadow_release_cb,
    };
    gm_vs_cache_configure_shadow_v2(&vc, true, false, false, &sops);

    /* 3. Concurrent 2-thread miss on the same IOSurface triggers ONLY 1 bind + 1 import + 0 unbinds. */
    pthread_barrier_t barrier;
    assert(pthread_barrier_init(&barrier, NULL, 2u) == 0);
    concurrent_bind_arg_t a0 = { .vc = &vc, .mock = &mock, .barrier = &barrier, .sid = 888u, .width = 1000u, .height = 800u };
    concurrent_bind_arg_t a1 = { .vc = &vc, .mock = &mock, .barrier = &barrier, .sid = 888u, .width = 1000u, .height = 800u };
    pthread_t t0, t1;
    assert(pthread_create(&t0, NULL, concurrent_shadow_bind_thread, &a0) == 0);
    assert(pthread_create(&t1, NULL, concurrent_shadow_bind_thread, &a1) == 0);
    pthread_join(t0, NULL);
    pthread_join(t1, NULL);
    pthread_barrier_destroy(&barrier);

    assert(a0.rc == VK_SUCCESS && a1.rc == VK_SUCCESS);
    assert(a0.img != VK_NULL_HANDLE && a0.img == a1.img && a0.vs_id == a1.vs_id);
    assert(a0.seed == 5ull && a1.seed == 5ull);
    assert(a0.ftok == UINT64_C(0x2222) && a0.fval == 42ull);
    assert(a1.ftok == UINT64_C(0x2222) && a1.fval == 42ull);
    assert(sctx.last_import_bpr == 4096u);
    assert(sctx.bind_calls == 1u && sctx.import_calls == 1u && sctx.unbind_calls == 0u);
    gm_vs_cache_put(&vc, a0.vs_id);
    gm_vs_cache_put(&vc, a1.vs_id);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    uint32_t    import_calls;
    uint32_t    destroy_calls;
    VkSemaphore last_destroyed;
    uintptr_t   next_sem;
} mock_fence_cache_ctx_t;

static int mock_fence_import_cb(void *ctx, uint64_t token, VkSemaphore *out_sem) {
    mock_fence_cache_ctx_t *m = (mock_fence_cache_ctx_t *)ctx;
    (void)token;
    m->import_calls++;
    m->next_sem += 0x10u;
    *out_sem = (VkSemaphore)(uintptr_t)m->next_sem;
    return 0;
}

static void mock_fence_destroy_cb(void *ctx, VkSemaphore sem) {
    mock_fence_cache_ctx_t *m = (mock_fence_cache_ctx_t *)ctx;
    m->destroy_calls++;
    m->last_destroyed = sem;
}

static void test_shadow_refcnt_deferred_retire_fence_lru_and_nonws_gates(void) {
    /* 1. Non-WS explicit opt-in must honor all kill-switches (iosurface/metal/zero_copy=0/force_dram=1). */
    assert(!gm_vs_shadow_nonws_consumer_enabled(false, true, true, NULL, NULL, NULL, NULL));
    assert(gm_vs_shadow_nonws_consumer_enabled(false, true, true, "vram-shadow", NULL, NULL, NULL));
    assert(gm_vs_shadow_nonws_consumer_enabled(false, true, true, NULL, "1", NULL, NULL));
    assert(!gm_vs_shadow_nonws_consumer_enabled(false, true, true, "iosurface", "1", NULL, NULL));
    assert(!gm_vs_shadow_nonws_consumer_enabled(false, true, true, "metal", "1", NULL, NULL));
    assert(!gm_vs_shadow_nonws_consumer_enabled(false, true, true, "vram-shadow", "1", "0", NULL));
    assert(!gm_vs_shadow_nonws_consumer_enabled(false, true, true, "vram-shadow", "0", NULL, NULL));
    assert(!gm_vs_shadow_nonws_consumer_enabled(false, true, true, "vram-shadow", "1", NULL, "1"));
    assert(!gm_vs_shadow_nonws_consumer_enabled(false, false, true, "vram-shadow", "1", NULL, NULL));

    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);

    /* 2. Shadow QUERY miss & capture eviction while refcnt > 0 never synchronously destroy VkImage. */
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);
    mock_shadow_ctx_t sctx = {
        .vkd = &vkd,
        .active = true,
        .sid = 901u,
        .bo_handle = 0x60000001u,
        .bo_size = 4096ull * 64ull,
        .seed = 1ull,
        .generation = 1ull,
        .pitch_bytes = 4096u,
        .last_submit_ns = 1000000ull,
    };
    gm_vs_shadow_ops_t sops = {
        .ctx = &sctx,
        .shadow_seed = mock_shadow_seed_cb,
        .shadow_bind = mock_shadow_bind_cb,
        .import_shadow_bo = mock_shadow_import_cb,
        .release_shadow_img = mock_shadow_release_cb,
    };
    gm_vs_cache_configure_shadow_v2(&vc, true, false, false, &sops);

    VkImage img1 = VK_NULL_HANDLE;
    uint64_t vs1 = 0ull, seed1 = 0ull;
    assert(gm_vs_cache_try_bind_shadow(&vc, 901u, 64u, 64u, 80u, "WindowServer",
                                       2000000ull, &img1, &vs1, &seed1) == VK_SUCCESS);
    assert(img1 != VK_NULL_HANDLE && vs1 != 0ull && sctx.release_calls == 0u);

    /* Producer disappears (QUERY miss) while texture still holds refcnt == 1 -> tombstoned, 0 destroys. */
    sctx.active = false;
    VkImage img_miss = VK_NULL_HANDLE;
    uint64_t vs_miss = 0ull, seed_miss = 0ull;
    assert(gm_vs_cache_try_bind_shadow(&vc, 901u, 64u, 64u, 80u, "WindowServer",
                                       3000000ull, &img_miss, &vs_miss, &seed_miss) ==
           VK_ERROR_FEATURE_NOT_PRESENT);
    assert(sctx.release_calls == 0u);

    /* Advance submitted_serial to simulate in-flight GPU work; dropping refcnt to 0 still defers release! */
    uint64_t ser1 = gm_memory_pool_next_serial(&pool);
    gm_vs_cache_put(&vc, vs1);
    assert(sctx.release_calls == 0u);

    /* Completing + reaping ser1 executes the deferred shadow image destroy cleanly. */
    gm_memory_pool_complete_serial(&pool, ser1);
    gm_memory_pool_reap(&pool, ser1, 4000000ull);
    assert(sctx.release_calls == 1u && sctx.unbind_calls == 0u);

    /* Capture eviction while refcnt > 0 also tombstones and defers UNBIND + image destroy. */
    sctx.active = true;
    sctx.seed = 2ull;
    VkImage img2 = VK_NULL_HANDLE;
    uint64_t vs2 = 0ull, seed2 = 0ull;
    assert(gm_vs_cache_try_bind_shadow(&vc, 901u, 64u, 64u, 80u, "WindowServer",
                                       5000000ull, &img2, &vs2, &seed2) == VK_SUCCESS);
    assert(gm_vs_cache_try_bind_shadow(&vc, 901u, 64u, 64u, 80u, "SCStreamCapture",
                                       6000000ull, &img_miss, &vs_miss, &seed_miss) ==
           VK_ERROR_NOT_PERMITTED_KHR);
    assert(sctx.release_calls == 1u && sctx.unbind_calls == 0u);
    uint64_t ser2 = gm_memory_pool_next_serial(&pool);
    gm_vs_cache_put(&vc, vs2);
    assert(sctx.release_calls == 1u && sctx.unbind_calls == 0u);
    gm_memory_pool_complete_serial(&pool, ser2);
    gm_memory_pool_reap(&pool, ser2, 7000000ull);
    assert(sctx.release_calls == 2u && sctx.unbind_calls == 1u);

    gm_vs_cache_destroy(&vc);

    /* 3. Refcounted shadow fence cache: never evicts pinned (refcnt > 0) semaphores; revives pending-reap. */
    mock_fence_cache_ctx_t fctx;
    memset(&fctx, 0, sizeof(fctx));
    gm_shadow_fence_cache_t fc;
    gm_shadow_fence_cache_init(&fc, &pool, &fctx, mock_fence_import_cb, mock_fence_destroy_cb);

    VkSemaphore sems[GM_SHADOW_FENCE_CACHE_CAP];
    for (uint32_t i = 0u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        sems[i] = gm_shadow_fence_cache_acquire(&fc, (uint64_t)(i + 1u));
        assert(sems[i] != VK_NULL_HANDLE);
    }
    assert(fctx.import_calls == GM_SHADOW_FENCE_CACHE_CAP && fctx.destroy_calls == 0u);

    /* All 32 slots pinned (refcnt == 1) -> token 33 fails closed with 0 imports and 0 evictions. */
    assert(gm_shadow_fence_cache_acquire(&fc, 33ull) == VK_NULL_HANDLE);
    assert(fctx.import_calls == GM_SHADOW_FENCE_CACHE_CAP && fctx.destroy_calls == 0u);

    /* Releasing token 1 allows token 33 to evict ONLY token 1 (deferred to submitted_serial + 1). */
    gm_shadow_fence_cache_release(&fc, 1ull);
    VkSemaphore sem33 = gm_shadow_fence_cache_acquire(&fc, 33ull);
    assert(sem33 != VK_NULL_HANDLE);
    assert(fctx.import_calls == GM_SHADOW_FENCE_CACHE_CAP + 1u && fctx.destroy_calls == 0u);

    /* Release token 2 and revive token 1 before its deferred reap runs -> 0 new import, cancels destroy! */
    gm_shadow_fence_cache_release(&fc, 2ull);
    VkSemaphore rev1 = gm_shadow_fence_cache_acquire(&fc, 1ull);
    assert(rev1 == sems[0]);
    assert(fctx.import_calls == GM_SHADOW_FENCE_CACHE_CAP + 1u && fctx.destroy_calls == 0u);

    /* Advance & complete serial past submitted_serial + 1 -> ONLY token 2's semaphore is destroyed! */
    uint64_t fser = gm_memory_pool_next_serial(&pool);
    gm_memory_pool_complete_serial(&pool, fser);
    gm_memory_pool_reap(&pool, fser, 9000000ull);
    assert(fctx.destroy_calls == 1u && fctx.last_destroyed == sems[1]);

    /* Release remaining held tokens and tear down cleanly (0 leaks). */
    gm_shadow_fence_cache_release(&fc, 1ull);
    gm_shadow_fence_cache_release(&fc, 33ull);
    for (uint32_t i = 2u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        gm_shadow_fence_cache_release(&fc, (uint64_t)(i + 1u));
    }
    gm_shadow_fence_cache_destroy(&fc);
    assert(fctx.destroy_calls == GM_SHADOW_FENCE_CACHE_CAP + 1u);

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_vram_surf_cache_t *vc;
    uint32_t              id;
    uint32_t              release_calls;
    bool                  unlocked_ok;
} mock_vs_ios_owner_t;

static void mock_vs_ios_owner_release(void *arg) {
    mock_vs_ios_owner_t *o = (mock_vs_ios_owner_t *)arg;
    /* Re-entering surface_mu via gm_vs_cache_lookup_existing proves release runs OUTSIDE surface_mu. */
    if (o->vc) {
        (void)gm_vs_cache_lookup_existing(o->vc, 0u, 0u, 0u, 0u, NULL, NULL, NULL, NULL, NULL);
        o->unlocked_ok = true;
    }
    o->release_calls++;
}

static void test_vs_cache_ios_owner_retain_evict_and_destroy(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, true) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    /* 1. Rejected bind (capture caller / unsupported size) releases incoming owner cleanly. */
    mock_vs_ios_owner_t rej_owner = { .vc = &vc, .id = 1u };
    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    assert(gm_vs_cache_observe_and_bind_owned(&vc, 100u, 256u, 256u, 80u, "SCStreamCapture",
                                              1000ull, &rej_owner, mock_vs_ios_owner_release,
                                              &img, &vs_id) == VK_ERROR_NOT_PERMITTED_KHR);
    assert(rej_owner.release_calls == 1u && rej_owner.unlocked_ok);
    mock_vs_ios_owner_t small_owner = { .vc = &vc, .id = 2u };
    assert(gm_vs_cache_bind_display_owned(&vc, 101u, 128u, 128u, 80u, 1100ull,
                                          &small_owner, mock_vs_ios_owner_release,
                                          &img, &vs_id, NULL, NULL) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(small_owner.release_calls == 1u && small_owner.unlocked_ok);

    /* 1b. Vulkan allocation failure clears the unadmitted slot and releases ios_owner outside lock. */
    mock_vs_ios_owner_t oom_owner = { .vc = &vc, .id = 3u };
    mock.inject_oom_countdown = 1;
    assert(gm_vs_cache_bind_display_owned(&vc, 102u, 256u, 256u, 80u, 1200ull,
                                          &oom_owner, mock_vs_ios_owner_release,
                                          &img, &vs_id, NULL, NULL) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(oom_owner.release_calls == 1u && oom_owner.unlocked_ok);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        assert(!vc.entries[i].occupied);
    }

    /* 2. Initial display bind retains owner; re-bind of same surface releases duplicate owner only. */
    mock_vs_ios_owner_t owners[GM_VS_CACHE_CAP + 2u];
    memset(owners, 0, sizeof(owners));
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP + 2u; ++i) {
        owners[i].vc = &vc;
        owners[i].id = i + 10u;
    }

    bool is_new = false;
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    assert(gm_vs_cache_bind_display_owned(&vc, 500u, 256u, 256u, 80u, 2000ull,
                                          &owners[0], mock_vs_ios_owner_release,
                                          &img, &vs_id, &is_new, &lay) == VK_SUCCESS);
    assert(is_new && owners[0].release_calls == 0u);

    mock_vs_ios_owner_t dup_owner = { .vc = &vc, .id = 999u };
    uint64_t vs_id2 = 0ull;
    assert(gm_vs_cache_bind_display_owned(&vc, 500u, 256u, 256u, 80u, 2100ull,
                                          &dup_owner, mock_vs_ios_owner_release,
                                          &img, &vs_id2, &is_new, &lay) == VK_SUCCESS);
    assert(!is_new && vs_id2 == vs_id);
    assert(dup_owner.release_calls == 1u && dup_owner.unlocked_ok);
    assert(owners[0].release_calls == 0u);
    gm_vs_cache_put(&vc, vs_id);
    gm_vs_cache_put(&vc, vs_id2);
    /* Still cached (refcnt == 0) so IOSurface owner remains retained to block kernel ID reuse! */
    assert(owners[0].release_calls == 0u);

    /* 3. Fill remaining cache slots, then bind one more to trigger LRU eviction of slot 0. */
    for (uint32_t i = 1u; i < GM_VS_CACHE_CAP; ++i) {
        uint64_t id_i = 0ull;
        assert(gm_vs_cache_bind_display_owned(&vc, 500u + i, 256u, 256u, 80u,
                                              3000ull + (uint64_t)i * 100ull,
                                              &owners[i], mock_vs_ios_owner_release,
                                              &img, &id_i, &is_new, &lay) == VK_SUCCESS);
        gm_vs_cache_put(&vc, id_i);
        assert(owners[i].release_calls == 0u);
    }

    uint64_t evict_id = 0ull;
    assert(gm_vs_cache_bind_display_owned(&vc, 900u, 256u, 256u, 80u, 90000ull,
                                          &owners[GM_VS_CACHE_CAP], mock_vs_ios_owner_release,
                                          &img, &evict_id, &is_new, &lay) == VK_SUCCESS);
    gm_vs_cache_put(&vc, evict_id);
    assert(owners[0].release_calls == 1u && owners[0].unlocked_ok);
    assert(owners[GM_VS_CACHE_CAP].release_calls == 0u);

    /* 4. Destroying cache releases every remaining retained IOSurface owner outside surface_mu. */
    gm_vs_cache_destroy(&vc);
    for (uint32_t i = 0u; i <= GM_VS_CACHE_CAP; ++i) {
        assert(owners[i].release_calls == 1u);
    }

    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_class2_storage_barrier_leak_fix_and_pressure_caps(void) {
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
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);

    /* 1. Observation-slot leak fix: write #1 (VK_INCOMPLETE) MUST release ios_owner immediately
     *    outside surface_mu and NEVER retain owners on unadmitted probe slots. */
    mock_vs_ios_owner_t probe_owners[16];
    memset(probe_owners, 0, sizeof(probe_owners));
    VkImage img = VK_NULL_HANDLE;
    uint64_t vs_id = 0ull;
    bool is_new = false;
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageUsageFlags usage = 0u;
    VkImageCreateFlags flags = 0u;
    bool has_storage = false;
    for (uint32_t i = 0u; i < 16u; ++i) {
        probe_owners[i].vc = &vc;
        probe_owners[i].id = 1000u + i;
        assert(gm_vs_cache_observe_and_bind_owned_ex(
                   &vc, 3000u + i, 512u, 512u, GM_PF_BGRA8Unorm, "HDRProcessor",
                   1000ull + i, true, &probe_owners[i], mock_vs_ios_owner_release,
                   &img, &vs_id, &is_new, &lay, &usage, &flags, &has_storage) == VK_INCOMPLETE);
        assert(img == VK_NULL_HANDLE && vs_id == 0ull);
        assert(probe_owners[i].release_calls == 1u && probe_owners[i].unlocked_ok);
    }
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc.entries[i].occupied) {
            assert(!vc.entries[i].admitted && vc.entries[i].ios_owner == NULL);
        }
    }

    /* Write #2 admits surface 3000: retains owner, sets STORAGE_BIT + EXTENDED_USAGE_BIT + MUTABLE. */
    mock_vs_ios_owner_t admit_owner = { .vc = &vc, .id = 2000u };
    assert(gm_vs_cache_observe_and_bind_owned_ex(
               &vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm, "HDRProcessor",
               2000ull, true, &admit_owner, mock_vs_ios_owner_release,
               &img, &vs_id, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(img != VK_NULL_HANDLE && vs_id != 0ull && is_new);
    assert(admit_owner.release_calls == 0u);
    assert(has_storage);
    assert((usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u);
    assert((flags & (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)) ==
           (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT));
    assert((mock.last_image_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u);
    assert((mock.last_image_flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) != 0u);

    /* 2. sRGB base with linear storage twin also gains STORAGE_BIT + EXTENDED_USAGE_BIT,
     *    while FP16 (no sRGB partner) gets STORAGE_BIT without EXTENDED_USAGE_BIT. */
    VkImage img_srgb = VK_NULL_HANDLE;
    uint64_t vs_srgb = 0ull;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3100u, 512u, 512u, GM_PF_BGRA8Unorm_sRGB, 2100ull, true,
               NULL, NULL, &img_srgb, &vs_srgb, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(has_storage && (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
           (flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) != 0u);
    gm_vs_cache_put(&vc, vs_srgb);

    VkImage img_fp16 = VK_NULL_HANDLE;
    uint64_t vs_fp16 = 0ull;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3101u, 512u, 512u, GM_PF_RGBA16Float, 2200ull, true,
               NULL, NULL, &img_fp16, &vs_fp16, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(has_storage && (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
           (flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) == 0u);
    gm_vs_cache_put(&vc, vs_fp16);

    /* 3. Storage probe fail-closed mismatch when physical device rejects STORAGE_BIT. */
    mock.omit_storage_image_support = true;
    mock_vs_ios_owner_t no_st_owner = { .vc = &vc, .id = 2001u };
    VkImage img_nost = VK_NULL_HANDLE;
    uint64_t vs_nost = 0ull;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3102u, 512u, 512u, GM_PF_RGBA16Float, 2300ull, true,
               &no_st_owner, mock_vs_ios_owner_release,
               &img_nost, &vs_nost, &is_new, &lay, &usage, &flags, &has_storage) ==
           VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(img_nost == VK_NULL_HANDLE && vs_nost == 0ull && no_st_owner.release_calls == 1u);

    /* Non-storage bind succeeds with has_storage=false; later require_storage=true fails closed. */
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3102u, 512u, 512u, GM_PF_RGBA16Float, 2310ull, false,
               NULL, NULL, &img_nost, &vs_nost, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(!has_storage && (usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0u);
    gm_vs_cache_put(&vc, vs_nost);

    mock_vs_ios_owner_t st_mismatch_owner = { .vc = &vc, .id = 2002u };
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 3102u, 512u, 512u, GM_PF_RGBA16Float, 2320ull, true,
               &st_mismatch_owner, mock_vs_ios_owner_release,
               &img_nost, &vs_nost, &is_new, &lay, &usage, &flags, &has_storage) ==
           VK_ERROR_FORMAT_NOT_SUPPORTED);
    assert(st_mismatch_owner.release_calls == 1u && st_mismatch_owner.unlocked_ok);
    mock.omit_storage_image_support = false;

    /* 4. Cross-CB needs_read_barrier stays armed until caller confirms attach with matching write_gen. */
    gm_vs_cache_set_seed(&vc, vs_id, 55u, true, 3000ull);
    gm_vs_cache_put(&vc, vs_id);

    bool needs_barrier = false;
    uint64_t write_gen = 0ull;
    uint32_t out_seed = 0u;
    bool seed_valid = false;
    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(seed_valid && out_seed == 55u && has_storage && needs_barrier && write_gen == 1ull);
    /* Simulate failed attach (e.g. storage mismatch / upload failure): do NOT clear read barrier. */
    gm_vs_cache_put(&vc, vs_id);

    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(needs_barrier && write_gen == 1ull);
    gm_vs_cache_clear_read_barrier(&vc, vs_id, write_gen);
    gm_vs_cache_put(&vc, vs_id);

    /* Next lookup without an intervening write observes needs_barrier == false. */
    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(!needs_barrier && write_gen == 1ull);
    gm_vs_cache_put(&vc, vs_id);

    /* Concurrent write advances write_gen: clearing with a stale write_gen MUST leave barrier armed. */
    gm_vs_cache_mark_dirty(&vc, vs_id, 3500ull);
    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(needs_barrier && write_gen == 2ull);
    gm_vs_cache_clear_read_barrier(&vc, vs_id, 1ull); /* stale gen -> ignored */
    gm_vs_cache_put(&vc, vs_id);
    assert(gm_vs_cache_lookup_existing_ex(&vc, 3000u, 512u, 512u, GM_PF_BGRA8Unorm,
                                          &img, &vs_id, &lay, &out_seed, &seed_valid,
                                          &usage, &flags, &has_storage, &needs_barrier, &write_gen));
    assert(needs_barrier && write_gen == 2ull);
    gm_vs_cache_clear_read_barrier(&vc, vs_id, write_gen);
    gm_vs_cache_put(&vc, vs_id);

    /* Reset cache cleanly for exact Class 2 byte-ceiling verification (512 / 96 / 0 MiB). */
    gm_vs_cache_destroy(&vc);
    assert(admit_owner.release_calls == 1u);

    gm_vs_cache_init(&vc, &vkd, &pool, true, false);
    assert(gm_vs_cache_class2_active_cap(&vc) == GM_VS_CLASS2_CAP_NORMAL_BYTES);
    assert(GM_VS_CLASS2_CAP_NORMAL_BYTES == (512ull << 20));
    gm_vs_cache_set_vram_pressure(&vc, 1u);
    assert(gm_vs_cache_class2_active_cap(&vc) == (96ull << 20));
    gm_vs_cache_set_vram_pressure(&vc, 2u);
    assert(gm_vs_cache_class2_active_cap(&vc) == 0ull);
    gm_vs_cache_set_vram_pressure(&vc, 0u);

    /* Admit a Class 1 display swapchain surface (64 MiB): MUST NOT count toward class2_vram_bytes. */
    uint64_t c1_id = 0ull;
    assert(gm_vs_cache_bind_display_owned_ex(
               &vc, 4000u, 4096u, 2048u, GM_PF_RGBA16Float, 1000ull, false,
               NULL, NULL, &img, &c1_id, &is_new, &lay, &usage, &flags, &has_storage) == VK_SUCCESS);
    assert(vc.class2_vram_bytes == 0ull);
    gm_vs_cache_put(&vc, c1_id);

    /* Fill Class 2 to exact 512 MiB ceiling: 8 x 64 MiB (4096x2048 RGBA16Float), all dirty. */
    uint64_t c2_ids[8] = { 0 };
    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint32_t sid = 4100u + i;
        assert(gm_vs_cache_observe_and_bind(&vc, sid, 4096u, 2048u, GM_PF_RGBA16Float,
                                            "HDRProcessor", 2000ull + i * 100ull, &img, &vs_id) == VK_INCOMPLETE);
        assert(gm_vs_cache_observe_and_bind(&vc, sid, 4096u, 2048u, GM_PF_RGBA16Float,
                                            "HDRProcessor", 2010ull + i * 100ull, &img, &vs_id) == VK_SUCCESS);
        c2_ids[i] = vs_id;
        gm_vs_cache_mark_dirty(&vc, vs_id, 2020ull + i * 100ull);
        gm_vs_cache_put(&vc, vs_id);
    }
    assert(vc.class2_vram_bytes == (512ull << 20));

    /* 9th 64 MiB Class 2 surface fails closed (OOM -> Path 3) because all 8 resident entries are dirty
     * and sync admission NEVER flushes dirty entries on ws_main_thread! */
    assert(gm_vs_cache_observe_and_bind(&vc, 4108u, 4096u, 2048u, GM_PF_RGBA16Float,
                                        "HDRProcessor", 3000ull, &img, &vs_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 4108u, 4096u, 2048u, GM_PF_RGBA16Float,
                                        "HDRProcessor", 3010ull, &img, &vs_id) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(vc.class2_vram_bytes == (512ull << 20));

    /* Mark oldest Class 2 entry clean -> next Class 2 admission evicts ONLY the clean LRU entry. */
    uint32_t dummy_flush = 0u;
    assert(gm_vs_cache_flush_one(&vc, c2_ids[0], count_flush_one_cb, &dummy_flush));
    assert(dummy_flush == 1u);
    assert(gm_vs_cache_observe_and_bind(&vc, 4109u, 4096u, 2048u, GM_PF_RGBA16Float,
                                        "HDRProcessor", 4000ull, &img, &vs_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 4109u, 4096u, 2048u, GM_PF_RGBA16Float,
                                        "HDRProcessor", 4010ull, &img, &vs_id) == VK_SUCCESS);
    gm_vs_cache_mark_dirty(&vc, vs_id, 4020ull);
    gm_vs_cache_put(&vc, vs_id);
    assert(vc.class2_vram_bytes == (512ull << 20));

    /* 5. WARN pressure (96 MiB cap): first prove failed readback fails closed (zero eviction,
     *    dirty_for_ios preserved, refcnt restored to 0, flushes_completed unchanged). */
    gm_vs_cache_set_vram_pressure(&vc, 1u);
    assert(gm_vs_cache_class2_over_cap(&vc));
    const uint64_t flushes_before_fail = vc.flushes_completed;
    vs_flush_rank_ctx_t fail_ctx = { .vkd = &vkd, .calls = 0u, .fail_flush = true };
    uint32_t evicted_fail = gm_vs_cache_evict_class2_for_pressure(
        &vc, vs_pressure_flush_acquires_queue_mu_cb, &fail_ctx);
    assert(evicted_fail == 0u && fail_ctx.calls == 8u);
    assert(vc.flushes_completed == flushes_before_fail);
    assert(vc.class2_vram_bytes == (512ull << 20));
    uint32_t dirty_c2_remaining = 0u;
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc.entries[i].occupied && vc.entries[i].admitted && vc.entries[i].is_class2) {
            assert(vc.entries[i].dirty_for_ios && vc.entries[i].refcnt == 0u);
            dirty_c2_remaining++;
        }
    }
    assert(dirty_c2_remaining == 8u);

    /* Succeeding pressure eviction flushes dirty entries outside surface_mu (acquires Rank 2
     * queue_mu inside callback) until class2_vram_bytes <= 96 MiB. */
    vs_flush_rank_ctx_t pctx = { .vkd = &vkd, .calls = 0u, .fail_flush = false };
    uint32_t evicted_warn = gm_vs_cache_evict_class2_for_pressure(
        &vc, vs_pressure_flush_acquires_queue_mu_cb, &pctx);
    assert(evicted_warn == 7u && pctx.calls == 7u);
    assert(vc.flushes_completed == flushes_before_fail + 7u);
    assert(vc.class2_vram_bytes == (64ull << 20));
    assert(!gm_vs_cache_class2_over_cap(&vc));

    /* 6. CRITICAL pressure (0 MiB cap): new Class 2 binds fail closed, pressure eviction drains to 0,
     *    while Class 1 display swapchain surface (sid 4000) stays untouched! */
    gm_vs_cache_set_vram_pressure(&vc, 2u);
    assert(gm_vs_cache_class2_over_cap(&vc));
    assert(gm_vs_cache_observe_and_bind(&vc, 4199u, 512u, 512u, GM_PF_BGRA8Unorm,
                                        "HDRProcessor", 5000ull, &img, &vs_id) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    uint32_t evicted_crit = gm_vs_cache_evict_class2_for_pressure(
        &vc, vs_pressure_flush_acquires_queue_mu_cb, &pctx);
    assert(evicted_crit == 1u && pctx.calls == 8u);
    assert(vc.class2_vram_bytes == 0ull);
    assert(!gm_vs_cache_class2_over_cap(&vc));

    /* Class 1 display surface 4000 is still resident. */
    assert(gm_vs_cache_lookup_existing(&vc, 4000u, 4096u, 2048u, GM_PF_RGBA16Float,
                                       &img, &vs_id, &lay, NULL, NULL));
    assert(vs_id == c1_id);
    gm_vs_cache_put(&vc, vs_id);

    gm_vs_cache_destroy(&vc);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_mutex_t *mu;
    uint32_t    calls;
} nested_cb_ctx_t;

static void nested_retire_locks_surface_cb(void *ctx) {
    nested_cb_ctx_t *c = (nested_cb_ctx_t *)ctx;
    gm_mutex_lock(c->mu);
    c->calls++;
    gm_mutex_unlock(c->mu);
}

static void flush_with_concurrent_write_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    gm_vram_surf_cache_t *vc = (gm_vram_surf_cache_t *)ctx;
    gm_vs_cache_mark_dirty(vc, e->vs_id, 5000ull);
}

static void test_lock_order_nested_pool_alloc_and_capture_syms(void) {
    /* Verify capture symbol matching covers WindowServer CaptureSurface/CGXCapture paths. */
    assert(gm_vs_caller_is_capture("CaptureSurfaceMetal::Populate"));
    assert(gm_vs_caller_is_capture("WS::Capture::Readback"));
    assert(gm_vs_caller_is_capture("CGXCaptureWindowList"));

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
    gm_memory_pool_init(&pool, &vkd, 64ull << 20);
    gm_impcache_t ic;
    gm_impcache_init(&ic, &vkd, true, 0u);
    assert(ic.mu.rank == GM_LOCK_RANK_CACHE);

    /* Enqueue a completed retire callback that acquires a Rank-3 SURFACE mutex. */
    gm_mutex_t surf_mu;
    gm_mutex_init(&surf_mu, GM_LOCK_RANK_SURFACE, "test_surface_mu");
    nested_cb_ctx_t cb_ctx = { .mu = &surf_mu, .calls = 0u };
    uint64_t ser = gm_memory_pool_next_serial(&pool);
    gm_memory_pool_defer_callback(&pool, nested_retire_locks_surface_cb, &cb_ctx, ser);
    gm_memory_pool_complete_serial(&pool, ser);

    /* Calling gm_memory_pool_alloc while holding a Rank-3 lock MUST defer the callback
     * rather than running it inline and aborting in gm_lock_order_abort. */
    gm_mutex_lock(&surf_mu);
    gm_mem_alloc_t alloc;
    assert(gm_memory_pool_alloc(&pool, 0u, 4096ull, 256ull, false, false, true, &alloc) == VK_SUCCESS);
    assert(cb_ctx.calls == 0u);
    gm_memory_pool_free(&pool, &alloc, 0ull);
    gm_mutex_unlock(&surf_mu);

    /* Next top-level reap (lock depth 0) drains the deferred callback cleanly. */
    gm_memory_pool_reap(&pool, ser, 1000000ull);
    assert(cb_ctx.calls == 1u);

    /* Capture flush by iosurface_id must flush dirty Class 1 & Class 2 VRAM entries
     * regardless of view format, preserve dirty_for_ios if a concurrent write advances
     * write_gen mid-flush, and leave uncached capture destinations unpromoted. */
    gm_vram_surf_cache_t vc;
    gm_vs_cache_init(&vc, &vkd, &pool, true, false);
    VkImage c1_img = VK_NULL_HANDLE, c2_img = VK_NULL_HANDLE;
    uint64_t c1_id = 0ull, c2_id = 0ull;
    bool c1_new = false;
    VkImageLayout c1_lay = VK_IMAGE_LAYOUT_UNDEFINED;
    assert(gm_vs_cache_bind_display(&vc, 7701u, 1920u, 1080u, 80u, 1000ull,
                                    &c1_img, &c1_id, &c1_new, &c1_lay) == VK_SUCCESS);
    gm_vs_cache_mark_dirty(&vc, c1_id, 2000ull);
    assert(gm_vs_cache_observe_and_bind(&vc, 7702u, 512u, 512u, 80u, "SkyLight", 1000ull,
                                        &c2_img, &c2_id) == VK_INCOMPLETE);
    assert(gm_vs_cache_observe_and_bind(&vc, 7702u, 512u, 512u, 80u, "SkyLight", 2000ull,
                                        &c2_img, &c2_id) == VK_SUCCESS);
    gm_vs_cache_mark_dirty(&vc, c2_id, 3000ull);

    uint32_t flushed = 0u;
    assert(gm_vs_cache_flush_iosurface(&vc, 7701u, count_flush_one_cb, &flushed) == 1u);
    assert(flushed == 1u);
    /* Second capture flush of already-clean surface is a no-op. */
    assert(gm_vs_cache_flush_iosurface(&vc, 7701u, count_flush_one_cb, &flushed) == 0u);
    /* Concurrent write during flush preserves dirty_for_ios so next capture flushes again. */
    assert(gm_vs_cache_flush_iosurface(&vc, 7702u, flush_with_concurrent_write_cb, &vc) == 1u);
    assert(gm_vs_cache_flush_iosurface(&vc, 7702u, count_flush_one_cb, &flushed) == 1u);
    assert(flushed == 2u);
    assert(gm_vs_cache_flush_iosurface(&vc, 7702u, count_flush_one_cb, &flushed) == 0u);
    assert(gm_vs_cache_flush_iosurface(&vc, 9999u, count_flush_one_cb, &flushed) == 0u);

    gm_vs_cache_put(&vc, c1_id);
    gm_vs_cache_put(&vc, c2_id);
    gm_vs_cache_destroy(&vc);

    gm_mutex_destroy(&surf_mu);
    gm_impcache_destroy(&ic);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_dual_display_cb_display_pipe_sync(void) {
    /* 1. Single-display or Display-0-only rdna4scan CB: zero-wait fast path preserved. */
    assert(!gm_cb_needs_display_pipe_sync(/*is_ws=*/true, /*has_disp=*/true,
                                          /*scanout_active=*/true,
                                          /*any_disp_needs_vs_flush=*/false,
                                          /*any_disp_unscanned=*/false));
    assert(gm_cb_allow_ws_async_sched(/*is_ws=*/true, /*scanout_active=*/true,
                                      /*needs_display_pipe_sync=*/false,
                                      /*has_non_vs_ios_write=*/false,
                                      /*has_ios_writebacks=*/false,
                                      /*has_event_segments=*/false,
                                      /*uses_compute_queue=*/false,
                                      /*has_pm4_submit=*/false,
                                      /*env_async_allowed=*/true));

    /* 2. Different-geometry dual display: Display-1-only CB (needs_vs_flush=true, scanout_active=true
     *    because Display 0 owns rdna4scan) MUST wait for GPU + DRAM flush before returning. */
    const bool disp1_sync = gm_cb_needs_display_pipe_sync(true, true, true, true, true);
    assert(disp1_sync);
    assert(!gm_cb_allow_ws_async_sched(true, true, disp1_sync,
                                       false, false, false, false, false, true));

    /* 3. Different-geometry dual display: mixed Display 0 + Display 1 CB (Display 0 scanned,
     *    Display 1 needs vs_flush) MUST wait for completion so Display 1 DRAM flush finishes. */
    const bool mixed_sync = gm_cb_needs_display_pipe_sync(true, true, true, true, false);
    assert(mixed_sync);
    assert(!gm_cb_allow_ws_async_sched(true, true, mixed_sync,
                                       false, false, false, false, false, true));

    /* 4. Display-0 CB where rdna4_scanout_record_in_cb declined (non-superseded _dispScanSlot < 0)
     *    MUST wait for completion so DisplayPipe fallback receives fresh DRAM. */
    const bool unscanned_sync = gm_cb_needs_display_pipe_sync(true, true, true, false, true);
    assert(unscanned_sync);
    assert(!gm_cb_allow_ws_async_sched(true, true, unscanned_sync,
                                       false, false, false, false, false, true));

    /* 5. Pre-scanout or same-geometry dual display (scanout_active=false) with display surface
     *    always syncs; non-display WS CB and non-WS client CB never trigger DisplayPipe sync. */
    assert(gm_cb_needs_display_pipe_sync(true, true, false, false, false));
    assert(!gm_cb_needs_display_pipe_sync(true, false, true, false, false));
    assert(!gm_cb_needs_display_pipe_sync(false, true, true, true, true));

    /* 6. Suppressed same-geometry 'BGRA' on 10-bit/HDR10 Display 0 (dfSlot == -2,
     *    skipped by gm_cb_publish_iosurfaces) MUST NOT trigger DisplayPipe sync even when
     *    rdna4_scanout_needs_vs_flush() reports true; different-geometry Display 1
     *    (dfSlot == -1 via bypassHold) MUST still require sync. */
    assert(!gm_cb_disp_surface_needs_sync(/*disp_slot=*/-2, /*scan_slot=*/-1,
                                          /*check_prepared_slots=*/true,
                                          /*needs_vs_flush=*/true));
    assert(gm_cb_disp_surface_needs_sync(/*disp_slot=*/-1, /*scan_slot=*/-1,
                                         /*check_prepared_slots=*/true,
                                         /*needs_vs_flush=*/true));
    assert(!gm_cb_disp_surface_needs_sync(/*disp_slot=*/0, /*scan_slot=*/1,
                                          /*check_prepared_slots=*/true,
                                          /*needs_vs_flush=*/false));
    assert(gm_cb_disp_surface_needs_sync(/*disp_slot=*/0, /*scan_slot=*/-1,
                                         /*check_prepared_slots=*/true,
                                         /*needs_vs_flush=*/false));
    /* Transient 3-slot contention (GM_SCAN_SLOT_TRANSIENT_BUSY == -2) on Display 0 keeps
     * ws_main_thread async when no DRAM flush is needed, and routes fallback asynchronously;
     * when needs_vs_flush == true (e.g. Display 1 / non-scanout), it stays fail-closed sync. */
    assert(!gm_cb_disp_surface_needs_sync(/*disp_slot=*/0, /*scan_slot=*/-2,
                                          /*check_prepared_slots=*/true,
                                          /*needs_vs_flush=*/false));
    assert(gm_cb_disp_surface_needs_sync(/*disp_slot=*/0, /*scan_slot=*/-2,
                                         /*check_prepared_slots=*/true,
                                         /*needs_vs_flush=*/true));
    assert(gm_cb_should_async_present_fallback(/*scan_active=*/true, /*needs_vs_flush=*/false, -2));
    assert(!gm_cb_should_async_present_fallback(/*scan_active=*/true, /*needs_vs_flush=*/true, -2));
    assert(!gm_cb_should_async_present_fallback(/*scan_active=*/false, /*needs_vs_flush=*/false, -2));
    assert(!gm_cb_should_async_present_fallback(/*scan_active=*/true, /*needs_vs_flush=*/false, -1));
    assert(!gm_cb_should_async_present_fallback(/*scan_active=*/true, /*needs_vs_flush=*/false, 0));
    /* CB containing only suppressed dfSlot == -2 surface keeps async sched fast path. */
    assert(!gm_cb_needs_display_pipe_sync(true, /*has_disp=*/false, true, false, false));
    assert(gm_cb_allow_ws_async_sched(true, true, false,
                                      false, false, false, false, false, true));

    /* 7. GARNET_NO_VS_ASYNC_SCHED=1 kill-switch still disables async sched even on Display 0. */
    assert(!gm_cb_allow_ws_async_sched(true, true, false,
                                       false, false, false, false, false, false));
}

static void test_impcache_byte_cap_lru_idle_and_active_protection(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
    /* Exercise floor budget (4 GiB VRAM -> 128 MiB app / 256 MiB WS) for 4 x 48 MiB eviction math. */
    vkd.bar.vram_bytes = 4ull << 30;

    gm_impcache_t app_c, ws_c;
    gm_impcache_init(&app_c, &vkd, false, 0u);
    gm_impcache_init(&ws_c, &vkd, true, 0u);
    assert(app_c.byte_cap == GM_IMPCACHE_APP_MIN_BYTE_CAP);
    assert(ws_c.byte_cap == GM_IMPCACHE_WS_MIN_BYTE_CAP);

    /* 1. LRU byte-cap eviction on idle entries: 4 x 48 MiB exceeds 128 MiB app cap. */
    const uint64_t surf_bytes = 48ull << 20;
    VkDeviceMemory mems[4] = { 0 };
    for (uint32_t i = 0u; i < 4u; ++i) {
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
        assert(vk.allocate_memory(vkd.dev, &mai, NULL, &mems[i]) == VK_SUCCESS);
        VkImage img = VK_NULL_HANDLE;
        VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);
        gm_imp_key_t k = {
            .iosurface_id = 1000u + i, .width = 3840u, .height = 2160u,
            .mtl_fmt = 80u, .bytes_per_row = 16384u, .plane = 0u,
        };
        assert(gm_impcache_insert_sized(&app_c, &k, mems[i], img, NULL, NULL,
                                        surf_bytes, (uint64_t)(i + 1u) * 1000ull));
        gm_impcache_unref(&app_c, mems[i], (uint64_t)(i + 1u) * 1000ull);
        assert(app_c.cached_bytes <= GM_IMPCACHE_APP_BYTE_CAP);
    }
    assert(app_c.count == 2u);
    assert(app_c.cached_bytes == 2ull * surf_bytes);
    assert(app_c.evictions == 2ull);

    /* Oldest entries (1000, 1001) were evicted; newest entries (1002, 1003) still hit. */
    VkDeviceMemory got_m = VK_NULL_HANDLE;
    VkImage got_i = VK_NULL_HANDLE;
    bool inited = false;
    gm_imp_key_t k_old = { .iosurface_id = 1000u, .width = 3840u, .height = 2160u, .mtl_fmt = 80u, .bytes_per_row = 16384u };
    gm_imp_key_t k_new = { .iosurface_id = 1003u, .width = 3840u, .height = 2160u, .mtl_fmt = 80u, .bytes_per_row = 16384u };
    assert(!gm_impcache_lookup(&app_c, &k_old, 5000ull, &got_m, &got_i, &inited));
    assert(gm_impcache_lookup(&app_c, &k_new, 5000ull, &got_m, &got_i, &inited));
    gm_impcache_unref(&app_c, got_m, 5000ull);

    /* 2. Flush idle entries cleanly via UINT64_MAX (OOM flush path). */
    assert(gm_impcache_evict_idle(&app_c, UINT64_MAX) == 2u);
    assert(app_c.count == 0u && app_c.cached_bytes == 0ull);

    /* 3. Active-entry protection: 3 x 48 MiB active entries (144 MiB > 128 MiB) must NEVER be
     * evicted while refcnt > 0, then trim cleanly to <= byte_cap the instant unref drops refcnt. */
    VkDeviceMemory act_mems[3] = { 0 };
    for (uint32_t i = 0u; i < 3u; ++i) {
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
        assert(vk.allocate_memory(vkd.dev, &mai, NULL, &act_mems[i]) == VK_SUCCESS);
        VkImage img = VK_NULL_HANDLE;
        VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);
        gm_imp_key_t k = {
            .iosurface_id = 2000u + i, .width = 3840u, .height = 2160u,
            .mtl_fmt = 80u, .bytes_per_row = 16384u, .plane = 0u,
        };
        assert(gm_impcache_insert_sized(&app_c, &k, act_mems[i], img, NULL, NULL,
                                        surf_bytes, 10000ull + (uint64_t)i * 1000ull));
    }
    assert(app_c.count == 3u && app_c.cached_bytes == 3ull * surf_bytes);
    assert(gm_impcache_evict_idle(&app_c, UINT64_MAX) == 0u);
    assert(app_c.count == 3u);

    /* Unref first active entry -> immediately evicted to restore cached_bytes <= byte_cap. */
    gm_impcache_unref(&app_c, act_mems[0], 20000ull);
    assert(app_c.count == 2u && app_c.cached_bytes == 2ull * surf_bytes);

    /* Unref remaining entries -> stay cached until GM_IMPCACHE_IDLE_NS expires, then evict cleanly. */
    gm_impcache_unref(&app_c, act_mems[1], 21000ull);
    gm_impcache_unref(&app_c, act_mems[2], 22000ull);
    assert(app_c.count == 2u);
    assert(gm_impcache_evict_idle(&app_c, 22000ull + GM_IMPCACHE_IDLE_NS - 1ull) == 1u);
    assert(app_c.count == 1u && app_c.cached_bytes == surf_bytes);
    assert(gm_impcache_evict_idle(&app_c, 22000ull + GM_IMPCACHE_IDLE_NS) == 1u);
    assert(app_c.count == 0u && app_c.cached_bytes == 0ull);

    gm_impcache_destroy(&ws_c);
    gm_impcache_destroy(&app_c);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_impcache_vram_scaled_caps_and_resize(void) {
    /* Pure VRAM-scaled cap curve across 0 / 4 / 8 / 16 / 24 GiB VRAM pools. */
    assert(gm_impcache_byte_cap_for_vram(0ull, true) == (256ull << 20));
    assert(gm_impcache_byte_cap_for_vram(0ull, false) == (128ull << 20));
    assert(gm_impcache_byte_cap_for_vram(4ull << 30, true) == (256ull << 20));
    assert(gm_impcache_byte_cap_for_vram(4ull << 30, false) == (128ull << 20));
    assert(gm_impcache_byte_cap_for_vram(8ull << 30, true) == (512ull << 20));
    assert(gm_impcache_byte_cap_for_vram(8ull << 30, false) == (256ull << 20));
    assert(gm_impcache_byte_cap_for_vram(16ull << 30, true) == (1024ull << 20));
    assert(gm_impcache_byte_cap_for_vram(16ull << 30, false) == (512ull << 20));
    assert(gm_impcache_byte_cap_for_vram(24ull << 30, true) == (1024ull << 20));
    assert(gm_impcache_byte_cap_for_vram(24ull << 30, false) == (512ull << 20));

    /* NULL device falls back to minimum floor budgets cleanly. */
    gm_impcache_t null_ws, null_app;
    gm_impcache_init(&null_ws, NULL, true, 0u);
    gm_impcache_init(&null_app, NULL, false, 0u);
    assert(null_ws.byte_cap == GM_IMPCACHE_WS_MIN_BYTE_CAP);
    assert(null_app.byte_cap == GM_IMPCACHE_APP_MIN_BYTE_CAP);
    gm_impcache_destroy(&null_ws);
    gm_impcache_destroy(&null_app);

    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
    vkd.bar.vram_bytes = 16ull << 30;

    gm_impcache_t ws_c, app_c;
    gm_impcache_init(&ws_c, &vkd, true, 0u);
    gm_impcache_init(&app_c, &vkd, false, 0u);
    assert(ws_c.byte_cap == (1024ull << 20));
    assert(app_c.byte_cap == (512ull << 20));

    /* 5 x 80 MiB 4K surfaces (400 MiB) stay resident in 16 GiB WS & App budgets with 0 evictions. */
    const uint64_t surf_4k = 80ull << 20;
    VkDeviceMemory ws_mems[5] = { 0 };
    for (uint32_t i = 0u; i < 5u; ++i) {
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096u };
        assert(vk.allocate_memory(vkd.dev, &mai, NULL, &ws_mems[i]) == VK_SUCCESS);
        VkImage img = VK_NULL_HANDLE;
        VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        assert(vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS);
        gm_imp_key_t k = {
            .iosurface_id = 3000u + i, .width = 3840u, .height = 2160u,
            .mtl_fmt = 80u, .bytes_per_row = 16384u, .plane = 0u,
        };
        assert(gm_impcache_insert_sized(&ws_c, &k, ws_mems[i], img, NULL, NULL,
                                        surf_4k, (uint64_t)(i + 1u) * 1000ull));
        if (i < 4u) {
            gm_impcache_unref(&ws_c, ws_mems[i], (uint64_t)(i + 1u) * 1000ull);
        }
    }
    assert(ws_c.count == 5u && ws_c.evictions == 0ull && ws_c.cached_bytes == 5ull * surf_4k);

    /* Dynamic resize down to 4 GiB floor (256 MiB WS) evicts oldest idle entries while protecting active entry #4. */
    gm_impcache_resize_budget(&ws_c, 4ull << 30, true);
    assert(ws_c.byte_cap == (256ull << 20));
    assert(ws_c.cached_bytes <= ws_c.byte_cap);
    assert(ws_c.evictions == 2ull && ws_c.count == 3u);
    gm_impcache_unref(&ws_c, ws_mems[4], 6000ull);

    gm_impcache_destroy(&ws_c);
    gm_impcache_destroy(&app_c);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

static void test_buf_tex_linear_imported_default_and_killswitch(void) {
    assert(gm_buf_tex_linear_imported_policy_enabled(NULL));
    assert(gm_buf_tex_linear_imported_policy_enabled(""));
    assert(gm_buf_tex_linear_imported_policy_enabled("0"));
    assert(gm_buf_tex_linear_imported_policy_enabled("2"));
    assert(!gm_buf_tex_linear_imported_policy_enabled("1"));

    /* Default-ON permits writable imported host buffers; kill-switch disables them while keeping Managed dual-copy ON. */
    const int default_allow = gm_buf_tex_linear_imported_policy_enabled(NULL) ? 1 : 0;
    const int killed_allow = gm_buf_tex_linear_imported_policy_enabled("1") ? 1 : 0;
    assert(garnet_buf_tex_linear_backing_ok(0, 1, 0, default_allow) == 1);
    assert(garnet_buf_tex_linear_backing_ok(0, 1, 0, killed_allow) == 0);
    /* Read-only imported host buffers are always rejected for linear backing. */
    assert(garnet_buf_tex_linear_backing_ok(0, 1, 1, default_allow) == 0);
    /* Managed dual-copy buffers remain enabled regardless of imported kill-switch. */
    assert(garnet_buf_tex_linear_backing_ok(1, 0, 0, killed_allow) == 1);
}

static void test_ioaccel_shared_vram_wait_sched_and_idle_flush_policy(void) {
    /* Shared-VRAM IOAccelResource2 writes skip legacy DRAM staging when a GPU timeline exists,
     * fail closed if no GPU timeline is available, and keep legacy non-VS IOSurfaces synchronous. */
    assert(!gm_cb_iosurface_write_needs_staging_sync(false, true, true));
    assert(gm_cb_iosurface_write_needs_staging_sync(false, true, false));
    assert(gm_cb_iosurface_write_needs_staging_sync(false, false, true));
    assert(!gm_cb_iosurface_write_needs_staging_sync(true, false, false));

    /* waitUntilScheduled stays non-blocking for published shared-VRAM writes and WS async frames,
     * while remaining synchronous for legacy DRAM-staging handoffs. */
    assert(!gm_cb_wait_scheduled_needs_completion(false, false, false, false));
    assert(!gm_cb_wait_scheduled_needs_completion(false, true, false, true));
    assert(!gm_cb_wait_scheduled_needs_completion(false, true, true, false));
    assert(gm_cb_wait_scheduled_needs_completion(true, false, false, true));
    assert(gm_cb_wait_scheduled_needs_completion(false, true, false, false));

    /* Idle readback flush bypass: shared-VRAM surfaces never enroll (kernel pageoff handles
     * IOSurfaceLock on demand); WS OPTIMAL+DCC display surfaces skip idle desktop flushes and
     * only run when capture/Screen Sharing or explicit CPU readback is active. */
    assert(!gm_vs_idle_flush_should_run(true, false, false));
    assert(!gm_vs_idle_flush_should_run(true, true, false));
    assert(!gm_vs_idle_flush_should_run(true, false, true));
    assert(!gm_vs_idle_flush_should_run(false, false, false));
    assert(gm_vs_idle_flush_should_run(false, true, false));
    assert(gm_vs_idle_flush_should_run(false, false, true));
}

typedef struct {
    mock_vk_state_t *mock;
    bool             ran;
    uint32_t         live_images_at_cb;
} ioaccel_retire_probe_t;

static void on_ioaccel_vram_mem_retire_probe(void *ctx) {
    ioaccel_retire_probe_t *pr = (ioaccel_retire_probe_t *)ctx;
    pr->ran = true;
    pr->live_images_at_cb = mock_vk_live_count(pr->mock, 3u);
}

static void test_ioaccel_tex_preflight_and_deferred_retire(void) {
    /* 1. Minimum bytesPerRow helper: regular, packed, compressed, and invalid inputs. */
    assert(gm_tex_min_row_bytes(16u, 1u, 1u) == 16ull);
    assert(gm_tex_min_row_bytes(16u, 2u, 1u) == 32ull);
    assert(gm_tex_min_row_bytes(16u, 4u, 1u) == 64ull);     /* BGRA8 / BGR10A2 */
    assert(gm_tex_min_row_bytes(16u, 8u, 1u) == 128ull);    /* RGBA16F */
    assert(gm_tex_min_row_bytes(16u, 16u, 1u) == 256ull);   /* RGBA32F */
    assert(gm_tex_min_row_bytes(1u, 8u, 4u) == 8ull);       /* BC1 1px -> 1 block */
    assert(gm_tex_min_row_bytes(5u, 8u, 4u) == 16ull);      /* BC1 5px -> 2 blocks */
    assert(gm_tex_min_row_bytes(17u, 16u, 4u) == 80ull);    /* BC7 17px -> 5 blocks */
    assert(gm_tex_min_row_bytes(0u, 4u, 1u) == 0ull);
    assert(gm_tex_min_row_bytes(16u, 0u, 1u) == 0ull);
    assert(gm_tex_min_row_bytes(16u, 4u, 0u) == 0ull);

    /* Base valid 64x64 BGRA8 IOSurface with 256B-aligned stride. */
    const gm_ioaccel_tex_preflight_t valid = {
        .texture_type = GM_TEX_2D,
        .storage_mode = GM_STORAGE_SHARED,
        .width = 64u,
        .height = 64u,
        .depth = 1u,
        .mipmap_level_count = 1u,
        .array_length = 1u,
        .sample_count = 1u,
        .plane = 0u,
        .plane_count = 0u,
        .plane_width = 64u,
        .plane_height = 64u,
        .bytes_per_block = 4u,
        .block_dim = 1u,
        .is_compressed = false,
        .is_depth_stencil = false,
        .bytes_per_row = 256ull,
        .plane_offset = 0ull,
        .alloc_size = 256ull * 64ull,
        .linear_align = 256ull,
        .max_dim_2d = 16384u,
    };
    assert(gm_ioaccel_tex_preflight_ok(&valid));
    assert(!gm_ioaccel_tex_preflight_ok(NULL));

    /* 2. Exact live regression cases: unaligned bytesPerRow (64, 128, 192, 448) MUST reject. */
    const uint64_t bad_bprs[] = { 64ull, 128ull, 192ull, 448ull };
    for (size_t i = 0u; i < sizeof(bad_bprs) / sizeof(bad_bprs[0]); ++i) {
        gm_ioaccel_tex_preflight_t t = valid;
        t.width = (uint32_t)(bad_bprs[i] / 4ull);
        t.plane_width = t.width;
        t.bytes_per_row = bad_bprs[i];
        t.alloc_size = bad_bprs[i] * t.height;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* Aligned strides (256, 512, 7680, 24064, 262144) succeed. */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.width = 16u; t.plane_width = 16u; t.bytes_per_row = 256ull; t.alloc_size = 256ull * 64ull;
        assert(gm_ioaccel_tex_preflight_ok(&t));
        t.storage_mode = GM_STORAGE_MANAGED;
        assert(gm_ioaccel_tex_preflight_ok(&t));

        t.width = 1920u; t.height = 1080u; t.plane_width = 1920u; t.plane_height = 1080u;
        t.bytes_per_row = 7680ull; t.alloc_size = 7680ull * 1080ull;
        assert(gm_ioaccel_tex_preflight_ok(&t));

        t.width = 3008u; t.height = 1692u; t.plane_width = 3008u; t.plane_height = 1692u;
        t.bytes_per_block = 8u; t.bytes_per_row = 24064ull; t.alloc_size = 24064ull * 1692ull;
        assert(gm_ioaccel_tex_preflight_ok(&t));

        t.width = 16384u; t.height = 1u; t.plane_width = 16384u; t.plane_height = 1u;
        t.bytes_per_block = 16u; t.bytes_per_row = 262144ull; t.alloc_size = 262144ull;
        assert(gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 3. Zero/insufficient stride, zero linearAlign, non-multiple of bpp, and max stride bounds. */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.linear_align = 0ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.bytes_per_row = 0ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.width = 100u; t.plane_width = 100u; /* minRowBytes = 400 > 256 */
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.linear_align = 2ull; t.bytes_per_row = 258ull; /* not divisible by bpp=4 */
        t.alloc_size = 258ull * 64ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.bytes_per_row = (uint64_t)valid.max_dim_2d * 4ull + 256ull;
        t.alloc_size = t.bytes_per_row * t.height;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 4. Planar YUV (NV12 / P010) and out-of-range planes MUST reject to Path 3 standin. */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.plane_count = 2u; t.plane = 0u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t.plane = 1u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_count = 0u; t.plane = 1u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_count = 1u; t.plane = 0u;
        assert(gm_ioaccel_tex_preflight_ok(&t));
        t.plane = 1u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_width = 32u; /* texture width 64 > plane width 32 */
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        /* Sub-rect descriptor wraps (width < plane_width or height < plane_height)
         * and missing plane dimensions MUST reject to Path 3 standin so Path A never
         * sends cropped dimensions to kernel IOACCEL_RES_IMPORT / pageon / pageoff. */
        t = valid;
        t.width = 32u; /* 32 < plane_width 64 */
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid;
        t.height = 32u; /* 32 < plane_height 64 */
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid;
        t.plane_width = 0u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid;
        t.plane_height = 0u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 5. Non-2D, mipmapped, array, MSAA, 3D, and dimension bounds. */
    {
        const uint32_t bad_types[] = {
            GM_TEX_1D, GM_TEX_1D_ARRAY, GM_TEX_2D_ARRAY, GM_TEX_2D_MS,
            GM_TEX_CUBE, GM_TEX_CUBE_ARRAY, GM_TEX_3D, GM_TEX_2D_MS_ARR, GM_TEX_BUFFER
        };
        for (size_t i = 0u; i < sizeof(bad_types) / sizeof(bad_types[0]); ++i) {
            gm_ioaccel_tex_preflight_t t = valid;
            t.texture_type = bad_types[i];
            assert(!gm_ioaccel_tex_preflight_ok(&t));
        }
        gm_ioaccel_tex_preflight_t t = valid;
        t.mipmap_level_count = 2u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.mipmap_level_count = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.array_length = 2u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.sample_count = 4u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.depth = 2u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.width = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.height = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.width = 16385u; t.plane_width = 16385u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.height = 16385u; t.plane_height = 16385u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.max_dim_2d = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 6. storageMode (Shared/Managed/Private valid; Memoryless/unknown rejected) and BC/DS. */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.storage_mode = GM_STORAGE_PRIVATE;
        assert(gm_ioaccel_tex_preflight_ok(&t));
        t.storage_mode = GM_STORAGE_MEMORYLESS;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
        t.storage_mode = 4u;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid; t.is_compressed = true; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.block_dim = 4u; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.is_depth_stencil = true; assert(!gm_ioaccel_tex_preflight_ok(&t));
        t = valid; t.bytes_per_block = 0u; assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 7. Plane offset alignment & allocSize bounds (overflow-safe). */
    {
        gm_ioaccel_tex_preflight_t t = valid;
        t.alloc_size = valid.bytes_per_row * valid.height - 1ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_offset = 4096ull;
        t.alloc_size = 4096ull + valid.bytes_per_row * valid.height;
        assert(gm_ioaccel_tex_preflight_ok(&t));

        t.alloc_size = 4096ull + valid.bytes_per_row * valid.height - 1ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_offset = 64ull; /* not 256B aligned */
        t.alloc_size = 64ull + valid.bytes_per_row * valid.height;
        assert(!gm_ioaccel_tex_preflight_ok(&t));

        t = valid;
        t.plane_offset = t.alloc_size + 256ull;
        assert(!gm_ioaccel_tex_preflight_ok(&t));
    }

    /* 8. Path A deferred teardown ordering: views & image destroy strictly before vkFreeMemory cb. */
    {
        mock_vk_state_t mock;
        mock_vk_init(&mock);
        mock_vk_bind_current(&mock);
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mock, &plat);

        gm_vk_device_t vkd;
        assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &vkd, 0u);

        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_B8G8R8A8_UNORM,
            .extent = { 64u, 64u, 1u },
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_LINEAR,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        };
        VkImage img = VK_NULL_HANDLE;
        assert(vkd.vk.create_image(vkd.dev, &ici, NULL, &img) == VK_SUCCESS && img != VK_NULL_HANDLE);

        const uint32_t live_before_retire = mock_vk_live_count(&mock, 3u);
        assert(live_before_retire >= 1u);

        const uint64_t ser = gm_memory_pool_next_serial(&pool);
        ioaccel_retire_probe_t probe = { .mock = &mock, .live_images_at_cb = 99u };
        gm_memory_pool_defer_image(&pool, img, VK_NULL_HANDLE, VK_NULL_HANDLE, 0ull, 0u, false, ser);
        gm_memory_pool_defer_callback(&pool, on_ioaccel_vram_mem_retire_probe, &probe, ser);

        /* Must remain deferred while GPU serial is still in flight. */
        assert(!probe.ran);
        assert(mock_vk_live_count(&mock, 3u) == live_before_retire);

        /* Once GPU completes serial, views & image destroy BEFORE memory-free callback fires. */
        gm_memory_pool_complete_serial(&pool, ser);
        gm_memory_pool_reap(&pool, ser, 1000000ull);
        assert(probe.ran);
        assert(probe.live_images_at_cb == 0u);

        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&vkd);
        assert(mock_vk_assert_no_leaks(&mock));
        mock_vk_destroy(&mock);
    }

    /* 9. Source-order pin: Path A preflight runs before super IOSurface init, and
     * [dev lazyInitialize] runs before checking [dev sharedRef] != NULL. */
    {
        FILE *fp = fopen("../garnet_textures.m", "rb");
        if (!fp) fp = fopen("src/garnet-metal/garnet_textures.m", "rb");
        assert(fp != NULL);
        assert(fseek(fp, 0, SEEK_END) == 0);
        long flen = ftell(fp);
        assert(flen > 0);
        rewind(fp);
        char *buf = (char *)malloc((size_t)flen + 1u);
        assert(buf != NULL);
        assert(fread(buf, 1u, (size_t)flen, fp) == (size_t)flen);
        buf[flen] = '\0';
        fclose(fp);

        const char *fn = strstr(buf, "- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d\n"
                                     "                     iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {");
        assert(fn != NULL);
        const char *preflight = strstr(fn, "gm_ioaccel_tex_preflight_ok(&pathAPreflight)");
        const char *lazy = strstr(fn, "@selector(lazyInitialize)");
        const char *shared_ref = strstr(fn, "@selector(sharedRef)");
        const char *super_init = strstr(fn, "self = [super initWithDevice:dev");
        assert(preflight != NULL && lazy != NULL && shared_ref != NULL && super_init != NULL);
        assert(preflight < lazy && lazy < shared_ref && shared_ref < super_init);
        free(buf);
    }

    /* 10. NoCopy deallocator tile pooling eligibility, _bufLinear per-CB host barrier policy,
     * and non-linear buffer-backed texture skipZero eligibility. */
    {
        /* Pooling allowed ONLY for deallocator-owned read-only tiles <= 2 MiB (kill-switchable). */
        assert(gm_nocopy_tile_pool_eligible(true, 1u /* ShaderRead */, 262144ull,
                                            GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(gm_nocopy_tile_pool_eligible(true, 1u | 16u /* ShaderRead|PixelFormatView */,
                                            GM_NOCOPY_TILE_POOL_MAX_BYTES,
                                            GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        /* deallocator == nil MUST stay true NoCopy (caller can mutate ptr in-place). */
        assert(!gm_nocopy_tile_pool_eligible(false, 1u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        /* Unknown (0), ShaderWrite (2), and RenderTarget (4) usages MUST stay true NoCopy. */
        assert(!gm_nocopy_tile_pool_eligible(true, 0u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(!gm_nocopy_tile_pool_eligible(true, 1u | 2u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(!gm_nocopy_tile_pool_eligible(true, 1u | 4u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        /* Over-cap, zero-length, and kill-switch reject cleanly. */
        assert(!gm_nocopy_tile_pool_eligible(true, 1u, GM_NOCOPY_TILE_POOL_MAX_BYTES + 1ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(!gm_nocopy_tile_pool_eligible(true, 1u, 0ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, false));
        assert(!gm_nocopy_tile_pool_eligible(true, 1u, 262144ull,
                                             GM_NOCOPY_TILE_POOL_MAX_BYTES, true));

        /* Writable _bufLinear textures require a HOST_WRITE preamble barrier on EVERY CB
         * (including after initial PREINITIALIZED -> GENERAL transition on UMQ), while
         * read-only _bufLinear textures only need the initial transition. */
        assert(gm_buf_tex_linear_needs_host_barrier(true, false, false, VK_IMAGE_LAYOUT_PREINITIALIZED));
        assert(gm_buf_tex_linear_needs_host_barrier(true, false, true, VK_IMAGE_LAYOUT_GENERAL));
        assert(gm_buf_tex_linear_needs_host_barrier(true, true, false, VK_IMAGE_LAYOUT_PREINITIALIZED));
        assert(!gm_buf_tex_linear_needs_host_barrier(true, true, true, VK_IMAGE_LAYOUT_GENERAL));
        assert(!gm_buf_tex_linear_needs_host_barrier(false, false, false, VK_IMAGE_LAYOUT_PREINITIALIZED));

        /* Non-linear fallback OPTIMAL textures can skip rdna4_mem_zero_reused() iff single-level
         * single-slice 2D 1x MSAA (100% overwritten by gm_record_buffer_to_2d_image_ex). */
        assert(gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 1u, 1u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 2u, 1u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 1u, 2u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 1u, 1u, 2u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D, 1u, 1u, 1u, 4u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_3D, 1u, 1u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_2D_ARRAY, 1u, 1u, 1u, 1u));
        assert(!gm_buf_tex_fallback_skip_zero_ok(GM_TEX_CUBE, 1u, 1u, 1u, 1u));
    }

    /* 11. Shared-texture IOSurface layout (copyIOSurfaceSharedTextureProperties:) and
     * end-to-end round-trip into Path A preflight with MTLStorageModePrivate. */
    {
        gm_shared_tex_iosurface_props_t lay;
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 256u, 256u, 1u,
                                               1u, 1u, 1u, 4u, false, false, 256ull, 16384u, NULL));

        /* Unaligned width (16x16 BGRA8 -> min 64B -> aligned up to 256B, page-aligned 4096B). */
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 16u, 16u, 1u,
                                              1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(lay.width == 16u && lay.height == 16u && lay.bytes_per_element == 4u);
        assert(lay.bytes_per_row == 256u && lay.alloc_size == 4096ull);
        assert(lay.iosurface_pixel_format == 0x42475241u); /* 'BGRA' */

        /* Round-trip into Path A preflight with MTLStorageModePrivate MUST succeed. */
        gm_ioaccel_tex_preflight_t rt = {
            .texture_type = GM_TEX_2D,
            .storage_mode = GM_STORAGE_PRIVATE,
            .width = lay.width,
            .height = lay.height,
            .depth = 1u,
            .mipmap_level_count = 1u,
            .array_length = 1u,
            .sample_count = 1u,
            .plane = 0u,
            .plane_count = 0u,
            .plane_width = lay.width,
            .plane_height = lay.height,
            .bytes_per_block = lay.bytes_per_element,
            .block_dim = 1u,
            .is_compressed = false,
            .is_depth_stencil = false,
            .bytes_per_row = lay.bytes_per_row,
            .plane_offset = 0ull,
            .alloc_size = lay.alloc_size,
            .linear_align = 256ull,
            .max_dim_2d = 16384u,
        };
        assert(gm_ioaccel_tex_preflight_ok(&rt));

        /* Non-power-of-two 300x200 BGRA8: minRow=1200 -> bpr=1280, allocSize=align4k(256000)=258048. */
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RGBA8Unorm_sRGB, 300u, 200u, 1u,
                                              1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 1280u && lay.alloc_size == 258048ull);
        assert(lay.iosurface_pixel_format == 0x52474241u); /* 'RGBA' */

        /* FourCC coverage: RGBA16F, BGR10A2, RGB10A2, R8, RG8, and generic RGBA32F (FourCC 0). */
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RGBA16Float, 64u, 64u, 1u,
                                              1u, 1u, 1u, 8u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 512u && lay.iosurface_pixel_format == 0x52476841u);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGR10A2Unorm, 64u, 64u, 1u,
                                              1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(lay.iosurface_pixel_format == 0x6C313072u);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RGB10A2Unorm, 64u, 64u, 1u,
                                              1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(lay.iosurface_pixel_format == 0x5231306Bu);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_R8Unorm, 64u, 64u, 1u,
                                              1u, 1u, 1u, 1u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 256u && lay.iosurface_pixel_format == 0x4C303038u);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RG8Unorm, 64u, 64u, 1u,
                                              1u, 1u, 1u, 2u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 256u && lay.iosurface_pixel_format == 0x32433038u);
        assert(gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_RGBA32Float, 64u, 64u, 1u,
                                              1u, 1u, 1u, 16u, false, false, 256ull, 16384u, &lay));
        assert(lay.bytes_per_row == 1024u && lay.iosurface_pixel_format == 0u);

        /* Reject non-2D, mipmapped, array, MSAA, 3D, compressed, depth/stencil, and out-of-bounds. */
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_3D, GM_PF_BGRA8Unorm, 64u, 64u, 1u,
                                               1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 64u, 64u, 1u,
                                               2u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 64u, 64u, 1u,
                                               1u, 2u, 1u, 4u, false, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 64u, 64u, 1u,
                                               1u, 1u, 4u, 4u, false, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BC1_RGBA, 64u, 64u, 1u,
                                               1u, 1u, 1u, 8u, true, false, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_Depth32Float, 64u, 64u, 1u,
                                               1u, 1u, 1u, 4u, false, true, 256ull, 16384u, &lay));
        assert(!gm_shared_tex_iosurface_layout(GM_TEX_2D, GM_PF_BGRA8Unorm, 16385u, 64u, 1u,
                                               1u, 1u, 1u, 4u, false, false, 256ull, 16384u, &lay));

        /* Source pin: GarnetDevice implements copyIOSurfaceSharedTextureProperties:. */
        FILE *dfp = fopen("../garnet_device.m", "rb");
        if (!dfp) dfp = fopen("src/garnet-metal/garnet_device.m", "rb");
        assert(dfp != NULL);
        assert(fseek(dfp, 0, SEEK_END) == 0);
        long dlen = ftell(dfp);
        assert(dlen > 0);
        rewind(dfp);
        char *dbuf = (char *)malloc((size_t)dlen + 1u);
        assert(dbuf != NULL);
        assert(fread(dbuf, 1u, (size_t)dlen, dfp) == (size_t)dlen);
        dbuf[dlen] = '\0';
        fclose(dfp);
        assert(strstr(dbuf, "- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)desc") != NULL);
        assert(strstr(dbuf, "kIOSurfaceAllocSize") != NULL);
        free(dbuf);
    }
}

int main(void) {
    test_ws_vram_surface_cache_and_dcc();
    test_present_hold_condvar_wakeups();
    test_impcache_and_hic_bounds();
    test_ws_shadow_consumer_quiescence_and_capture();
    test_v021_vs_cache_refcnt_eviction_and_unlock_flush();
    test_abi20_multi_consumer_shadow_and_pressure();
    test_class1_display_vram_bind_and_layout();
    test_fullbar_default_on_atomic_bind_pitch_and_concurrent_miss();
    test_shadow_refcnt_deferred_retire_fence_lru_and_nonws_gates();
    test_vs_cache_ios_owner_retain_evict_and_destroy();
    test_class2_storage_barrier_leak_fix_and_pressure_caps();
    test_lock_order_nested_pool_alloc_and_capture_syms();
    test_dual_display_cb_display_pipe_sync();
    test_impcache_byte_cap_lru_idle_and_active_protection();
    test_impcache_vram_scaled_caps_and_resize();
    test_buf_tex_linear_imported_default_and_killswitch();
    test_ioaccel_shared_vram_wait_sched_and_idle_flush_policy();
    test_ioaccel_tex_preflight_and_deferred_retire();
    printf("PASS test-core-surface-display\n");
    return 0;
}
