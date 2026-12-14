/*
 * test-dispflip.c - C11 behavioral tests for gm_dispflip_t:
 * multi-slot scanout acquire/retry/supersede/complete, damage-rect union/clamp,
 * adaptive Present Hold decay after 8 single-pass frames and COMP re-arm, and
 * display-commit invalidation via garnet_display_commits.h.
 */
#include "core/gm_surface_display.h"
#include "garnet_display_commits.h"
#include "garnet_scanout_flip_pure.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_scanout_flip_state_and_fallbacks(void) {
    /* Kill-switches and process eligibility. */
    assert(gm_scanout_enabled(true, false, false, NULL));
    assert(gm_scanout_enabled(true, false, false, "1"));
    assert(!gm_scanout_enabled(true, false, false, "0"));
    assert(!gm_scanout_enabled(true, false, true, NULL));
    assert(!gm_scanout_enabled(false, false, false, NULL));
    assert(gm_scanout_enabled(false, true, false, NULL));

    /* Plane query validation across generic SDR and 10-bit modes. */
    struct rdna4n_scan_query q;
    memset(&q, 0, sizeof(q));
    q.flags = RDNA4N_SCANQ_LIT | RDNA4N_SCANQ_GEOM_OK;
    q.plane_w = 1920u;
    q.plane_h = 1080u;
    q.pitch_px = 1920u;
    q.hubp_format = RDNA4N_SCAN_FMT_ARGB8888;
    uint32_t pitch = 0u;
    uint64_t slotBytes = 0ull;
    assert(gm_scanout_query_valid(&q, false, &pitch, &slotBytes));
    assert(pitch == 7680u && (slotBytes & 65535ull) == 0ull && slotBytes >= (uint64_t)pitch * 1080u);

    /* ARGB2101010 requires raw selector 11 passthrough. */
    q.plane_w = 2560u;
    q.plane_h = 1440u;
    q.pitch_px = 2560u;
    q.hubp_format = RDNA4N_SCAN_FMT_ARGB2101010;
    assert(!gm_scanout_query_valid(&q, false, &pitch, &slotBytes));
    assert(gm_scanout_query_valid(&q, true, &pitch, &slotBytes));
    assert(pitch == 10240u);

    /* Reject missing GEOM_OK or under-sized pitch. */
    q.flags = RDNA4N_SCANQ_LIT;
    assert(!gm_scanout_query_valid(&q, true, &pitch, &slotBytes));
    q.flags = RDNA4N_SCANQ_GEOM_OK;
    q.pitch_px = 2000u;
    assert(!gm_scanout_query_valid(&q, true, &pitch, &slotBytes));

    /* Surface match: exact dims, pitch, allocation, and pixel format. */
    assert(gm_scanout_surface_matches(1920u, 1080u, 7680u, RDNA4N_SCAN_FMT_ARGB8888,
                                      1920u, 1080u, 7680u, 7680u * 1080u, GM_SCAN_FOURCC_BGRA));
    assert(!gm_scanout_surface_matches(1920u, 1080u, 7680u, RDNA4N_SCAN_FMT_ARGB8888,
                                       1920u, 1080u, 7680u, 7680u * 1080u, GM_SCAN_FOURCC_L10R));
    assert(gm_scanout_surface_matches(2560u, 1440u, 10240u, RDNA4N_SCAN_FMT_ARGB2101010,
                                      2560u, 1440u, 10240u, 10240u * 1440u, GM_SCAN_FOURCC_L10R));
    assert(!gm_scanout_surface_matches(1920u, 1080u, 7680u, RDNA4N_SCAN_FMT_ARGB8888,
                                       1280u, 720u, 5120u, 5120u * 720u, GM_SCAN_FOURCC_BGRA));
    assert(!gm_scanout_surface_matches(1920u, 1080u, 7680u, RDNA4N_SCAN_FMT_ARGB8888,
                                       1920u, 1080u, 7680u, 4096u, GM_SCAN_FOURCC_BGRA));

    /* Acquire transient retry budget and fail-closed cutoff. */
    uint32_t tf = 0u;
    assert(gm_scanout_acquire_verdict(-EBUSY, &tf, 2u) == GM_SCANOUT_ACQ_RETRY && tf == 1u);
    assert(gm_scanout_acquire_verdict(-ENODEV, &tf, 2u) == GM_SCANOUT_ACQ_RETRY && tf == 2u);
    assert(gm_scanout_acquire_verdict(-EBUSY, &tf, 2u) == GM_SCANOUT_ACQ_FAIL_CLOSED && tf == 0u);
    assert(gm_scanout_acquire_verdict(-EPERM, &tf, 2u) == GM_SCANOUT_ACQ_FAIL_CLOSED);
    tf = 1u;
    assert(gm_scanout_acquire_verdict(0, &tf, 2u) == GM_SCANOUT_ACQ_OK && tf == 0u);

    /* Status verdict: healthy, mode-change/DPMS rebind, and storm/fault/watchdog fail-closed. */
    struct rdna4n_scan_status st;
    memset(&st, 0, sizeof(st));
    st.acquired = 1u;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_OK);
    st.flags = RDNA4N_SCANST_STORM;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_FAIL_CLOSED);
    st.acquired = 0u;
    st.flags = RDNA4N_SCANST_MODE_CHANGE;
    st.watchdog_restores = 0u;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_MODE_CHANGE);
    /* Clean non-storm, non-fault, non-watchdog restore in flight (e.g. DPMS/modeset) rebinds cleanly. */
    st.acquired = 0u;
    st.flags = RDNA4N_SCANST_MODE_CHANGE | RDNA4N_SCANST_RESTORING;
    st.watchdog_restores = 0u;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_MODE_CHANGE);
    st.acquired = 1u;
    st.flags = RDNA4N_SCANST_RESTORING;
    st.watchdog_restores = 0u;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_MODE_CHANGE);
    st.flags = RDNA4N_SCANST_RESTORING | RDNA4N_SCANST_WANT_RESTORE;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_FAIL_CLOSED);
    st.flags = RDNA4N_SCANST_RESTORING;
    st.watchdog_restores = 1u;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_FAIL_CLOSED);
    st.acquired = 0u;
    st.flags = 0u;
    st.watchdog_restores = 0u;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_FAIL_CLOSED);
    st.acquired = 0u;
    st.flags = RDNA4N_SCANST_MODE_CHANGE;
    st.watchdog_restores = 1u;
    assert(gm_scanout_status_verdict(0, &st) == GM_SCANOUT_ST_FAIL_CLOSED);
    assert(gm_scanout_status_verdict(-EIO, &st) == GM_SCANOUT_ST_FAIL_CLOSED);

    /* DPMS-blanked query clears LIT and GEOM_OK: query_valid stays false so clients defer
     * re-acquisition on cooldown instead of burning acquire retries into permanent OFF. */
    struct rdna4n_scan_query dq;
    memset(&dq, 0, sizeof(dq));
    dq.flags = RDNA4N_SCANQ_NATIVE;
    dq.plane_w = 2560u;
    dq.plane_h = 1600u;
    dq.pitch_px = 2560u;
    dq.hubp_format = RDNA4N_SCAN_FMT_ARGB2101010;
    assert(!gm_scanout_query_valid(&dq, true, &pitch, &slotBytes));
    dq.flags = RDNA4N_SCANQ_NATIVE | RDNA4N_SCANQ_LIT | RDNA4N_SCANQ_GEOM_OK;
    assert(gm_scanout_query_valid(&dq, true, &pitch, &slotBytes) && pitch == 10240u);

    /* Present verdict mapping. */
    assert(gm_scanout_present_verdict(0) == GM_SCANOUT_PRES_OK);
    assert(gm_scanout_present_verdict(-EBUSY) == GM_SCANOUT_PRES_BUSY);
    assert(gm_scanout_present_verdict(-ENODEV) == GM_SCANOUT_PRES_CHECK_STATUS);
    assert(gm_scanout_present_verdict(-EIO) == GM_SCANOUT_PRES_FAIL_CLOSED);

    /* Reusable slot selection skips pending/in-use/locally-busy slots. */
    memset(&st, 0, sizeof(st));
    const uint32_t kslots[RDNA4N_SCAN_MAX_SLOTS] = { 0u, 1u, 2u };
    bool localBusy[RDNA4N_SCAN_MAX_SLOTS] = { false, false, false };
    st.slot[0].used = 1u; st.slot[0].flags = RDNA4N_SCANSLOT_INUSE;
    st.slot[1].used = 1u; st.slot[1].flags = RDNA4N_SCANSLOT_REUSABLE;
    st.slot[2].used = 1u; st.slot[2].flags = RDNA4N_SCANSLOT_REUSABLE | RDNA4N_SCANSLOT_PENDING;
    assert(gm_scanout_pick_reusable_slot(&st, kslots, localBusy, RDNA4N_SCAN_MAX_SLOTS, 0u) == 1);
    localBusy[1] = true;
    assert(gm_scanout_pick_reusable_slot(&st, kslots, localBusy, RDNA4N_SCAN_MAX_SLOTS, 0u) == -1);

    /* Stale-serial rejection: newer retired frame supersedes older retrying frame. */
    assert(gm_scanout_serial_is_current(0ull, 10ull, 12ull));
    assert(!gm_scanout_serial_is_current(10ull, 10ull, 10ull));
    assert(!gm_scanout_serial_is_current(9ull, 10ull, 10ull));
    assert(gm_scanout_serial_is_current(11ull, 10ull, 11ull));
    assert(!gm_scanout_serial_is_current(11ull, 10ull, 12ull));
    assert(gm_scanout_serial_is_current(12ull, 10ull, 12ull));

    /* Retry-slot reclamation: prefer idle slot; reclaim sleeping retry slot only when tight;
     * never reclaim in-flight non-retry busy slot or kernel INUSE/PENDING slot. */
    bool retryBusy[RDNA4N_SCAN_MAX_SLOTS] = { false, false, false };
    bool reclaimed = false;
    assert(gm_scanout_pick_reusable_or_retry_slot(&st, kslots, localBusy, retryBusy,
                                                  RDNA4N_SCAN_MAX_SLOTS, 0u, &reclaimed) == -1);
    assert(!reclaimed);
    retryBusy[0] = true; /* INUSE in kernel: must NOT reclaim. */
    retryBusy[2] = true; /* PENDING in kernel: must NOT reclaim. */
    assert(gm_scanout_pick_reusable_or_retry_slot(&st, kslots, localBusy, retryBusy,
                                                  RDNA4N_SCAN_MAX_SLOTS, 0u, &reclaimed) == -1);
    assert(!reclaimed);
    retryBusy[1] = true; /* REUSABLE in kernel and only sleeping in retry: reclaim cleanly. */
    assert(gm_scanout_pick_reusable_or_retry_slot(&st, kslots, localBusy, retryBusy,
                                                  RDNA4N_SCAN_MAX_SLOTS, 0u, &reclaimed) == 1);
    assert(reclaimed);
    /* When an idle reusable slot exists, prefer it over reclaiming a retry slot. */
    st.slot[2].flags = RDNA4N_SCANSLOT_REUSABLE;
    retryBusy[2] = false;
    assert(gm_scanout_pick_reusable_or_retry_slot(&st, kslots, localBusy, retryBusy,
                                                  RDNA4N_SCAN_MAX_SLOTS, 0u, &reclaimed) == 2);
    assert(!reclaimed);

    /* Secondary BGRA status probe rate-limiting: zero ioctls when 'l10r' is recent or
     * a poll just ran within 50 ms; re-enables once both exceed cooldown. */
    const uint64_t cd = UINT64_C(50000000);
    assert(!gm_scanout_should_poll_bgra_status(100000000ull, 80000000ull, 0ull, cd));
    assert(gm_scanout_should_poll_bgra_status(130000000ull, 80000000ull, 0ull, cd));
    assert(!gm_scanout_should_poll_bgra_status(150000000ull, 80000000ull, 130000000ull, cd));
    assert(gm_scanout_should_poll_bgra_status(180000000ull, 80000000ull, 130000000ull, cd));
    assert(gm_scanout_should_poll_bgra_status(180000000ull, 0ull, 0ull, cd));
}

static void test_shared_primary_across_modeset(void) {
    const uint32_t primary = RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE;
    const uint32_t secondary = RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE;
    const uint32_t composite = rdna4df_draw_bits("UberCompositeFragment");
    assert(!gm_scanout_primary_write(true, true, false, 0u));
    assert(!gm_scanout_primary_write(false, true, false, primary));
    assert(!gm_scanout_primary_write(true, false, false, primary));
    assert(!gm_scanout_primary_write(true, true, true, primary));
    assert(gm_scanout_secondary_write(secondary));
    assert(!gm_scanout_secondary_write(primary));
    assert(!gm_scanout_secondary_write(0u));
    /* MTLTextureUsageUnknown (0) and MTLTextureUsageRenderTarget (4) allow primary writes;
     * ShaderRead-only (1) does not. */
    assert(gm_scanout_rt_usage_allows_primary(0u));
    assert(gm_scanout_rt_usage_allows_primary(4u));
    assert(gm_scanout_rt_usage_allows_primary(1u | 4u));
    assert(!gm_scanout_rt_usage_allows_primary(1u));
    assert(!gm_scanout_rt_usage_allows_primary(2u));
    /* Post-modeset single-display or distinct-geometry ioaccel_vram swapchain surfaces
     * whose _primaryPlane has not latched yet must NOT be blocked from re-acquiring scanout,
     * while confirmed secondary surfaces and ambiguous dual_same_geom surfaces ARE rejected. */
    assert(!gm_scanout_ioaccel_vram_reject(false, false, true, true));
    assert(!gm_scanout_ioaccel_vram_reject(true, false, false, false));
    assert(!gm_scanout_ioaccel_vram_reject(true, true, false, false));
    assert(!gm_scanout_ioaccel_vram_reject(true, true, false, true));
    assert(gm_scanout_ioaccel_vram_reject(true, false, true, false));
    assert(gm_scanout_ioaccel_vram_reject(true, false, true, true));
    assert(gm_scanout_ioaccel_vram_reject(true, false, false, true));
    assert(!rdna4df_should_present(composite, 0, 0));
    assert(!rdna4df_should_present(composite | RDNA4DF_W_PRIMARY_PLANE | RDNA4DF_W_SHADER_FALLBACK, 0, 0));
    assert(!rdna4df_should_present(RDNA4DF_W_DRAW_FILL | RDNA4DF_W_PRIMARY_PLANE, 0, 0));

    struct rdna4n_scan_status live = { .acquired = 1u };
    struct rdna4n_scan_query query = { .plane_w = 3840u, .plane_h = 2160u, .pitch_px = 3840u,
                                      .hubp_format = RDNA4N_SCAN_FMT_ARGB8888, .flags = RDNA4N_SCANQ_GEOM_OK };
    uint32_t failures = 0u, cursor = 0u;
    const uint32_t slots[] = { 2u, 0u, 1u };
    uint64_t serial = 0u;
    for (unsigned generation = 0u; generation < 2u; ++generation) {
        if (generation != 0u) {
            live = (struct rdna4n_scan_status){ .flags = RDNA4N_SCANST_MODE_CHANGE };
            assert(gm_scanout_status_verdict(0, &live) == GM_SCANOUT_ST_MODE_CHANGE);
            query.flags = 0u;
            assert(!gm_scanout_query_valid(&query, true, NULL, NULL));
            assert(gm_scanout_acquire_verdict(-EBUSY, &failures, 60u) == GM_SCANOUT_ACQ_RETRY);
            query.flags = RDNA4N_SCANQ_GEOM_OK;
            query.hubp_format = RDNA4N_SCAN_FMT_ARGB2101010;
            assert(gm_scanout_acquire_verdict(0, &failures, 60u) == GM_SCANOUT_ACQ_OK);
            live = (struct rdna4n_scan_status){ .acquired = 1u };
        }
        uint32_t pitch = 0u;
        assert(gm_scanout_query_valid(&query, true, &pitch, NULL));
        assert(gm_scanout_surface_matches(3840u, 2160u, pitch, query.hubp_format,
            3840u, 2160u, pitch, (size_t)pitch * 2160u, generation ? GM_SCAN_FOURCC_L10R : GM_SCAN_FOURCC_BGRA));
        for (uint32_t frame = 0u; frame < 120u; ++frame) {
            const uint32_t mask = composite | (gm_scanout_primary_write(true, true, false, primary)
                ? RDNA4DF_W_PRIMARY_PLANE : 0u);
            assert(rdna4df_should_present(mask, 0, 0));
            assert(gm_scanout_status_verdict(0, &live) == GM_SCANOUT_ST_OK);
            const uint32_t previous = (cursor + 2u) % 3u;
            for (uint32_t index = 0u; index < 3u; ++index) {
                live.slot[slots[index]].used = 1u;
                live.slot[slots[index]].flags = index == previous ? RDNA4N_SCANSLOT_INUSE : RDNA4N_SCANSLOT_REUSABLE;
            }
            const int slot = gm_scanout_pick_reusable_slot(&live, slots, NULL, 3u, cursor);
            assert(slot == (int)cursor);
            assert(gm_scanout_serial_is_current(serial + 1u, serial, serial + 1u));
            ++serial;
            cursor = ((uint32_t)slot + 1u) % 3u;
        }
    }
}

static void test_authoritative_ioaccel_display_routing(void) {
    /* MTLTextureUsageUnknown (0), ShaderWrite (2), and RenderTarget (4) all allow writes;
     * ShaderRead-only (1) does not. */
    assert(gm_mtl_usage_allows_write(0u));
    assert(gm_mtl_usage_allows_write(2u));
    assert(gm_mtl_usage_allows_write(4u));
    assert(gm_mtl_usage_allows_write(1u | 2u));
    assert(gm_mtl_usage_allows_write(1u | 4u));
    assert(!gm_mtl_usage_allows_write(1u));
    assert(!gm_mtl_usage_allows_write(16u));

    /* Default sideband gating rejects ALL display formats (including 'RGhA' and 'w30r')
     * so GarnetDisplayPipe owns zero-copy linear VRAM flips without sideband hijacking;
     * emergency triage opt-in (GARNET_LEGACY_SIDEBAND_SCANOUT=1) restores 'RGhA'/'w30r'
     * only, while explicit test mode allows all formats. */
    assert(!gm_scanout_sideband_fourcc_allowed(GM_SCAN_FOURCC_RGHA));
    assert(!gm_scanout_sideband_fourcc_allowed(GM_SCAN_FOURCC_W30R));
    assert(!gm_scanout_sideband_fourcc_allowed(GM_SCAN_FOURCC_BGRA));
    assert(!gm_scanout_sideband_fourcc_allowed(GM_SCAN_FOURCC_L10R));
    assert(!gm_scanout_sideband_fourcc_allowed(GM_SCAN_FOURCC_AB30));
    assert(!gm_scanout_sideband_fourcc_allowed(0u));

    assert(!gm_scanout_legacy_sideband_opt_in(NULL));
    assert(!gm_scanout_legacy_sideband_opt_in(""));
    assert(!gm_scanout_legacy_sideband_opt_in("0"));
    assert(!gm_scanout_legacy_sideband_opt_in("10"));
    assert(gm_scanout_legacy_sideband_opt_in("1"));

    assert(!gm_scanout_sideband_allowed(GM_SCAN_FOURCC_RGHA, false, false));
    assert(!gm_scanout_sideband_allowed(GM_SCAN_FOURCC_W30R, false, false));
    assert(!gm_scanout_sideband_allowed(GM_SCAN_FOURCC_BGRA, false, false));
    assert(!gm_scanout_sideband_allowed(GM_SCAN_FOURCC_L10R, false, false));
    assert(!gm_scanout_sideband_allowed(GM_SCAN_FOURCC_AB30, false, false));
    assert(gm_scanout_sideband_allowed(GM_SCAN_FOURCC_RGHA, true, false));
    assert(gm_scanout_sideband_allowed(GM_SCAN_FOURCC_W30R, true, false));
    assert(!gm_scanout_sideband_allowed(GM_SCAN_FOURCC_BGRA, true, false));
    assert(!gm_scanout_sideband_allowed(GM_SCAN_FOURCC_L10R, true, false));
    assert(gm_scanout_sideband_allowed(GM_SCAN_FOURCC_BGRA, false, true));
    assert(gm_scanout_sideband_allowed(GM_SCAN_FOURCC_RGHA, false, true));

    /* Single authoritative backing + symmetric cache affinity (zero split-brain):
     * - By default, ALL 4 native display formats ('BGRA', 'l10r'/'AB30', 'w30r', and
     *   8-BPP FP16 'RGhA') route to ioaccel_vram for both disp=true and disp=false wraps.
     * - Under explicit emergency triage opt-in, fresh disp=true 'RGhA'/'w30r' stays on standin.
     * - Any IOSurfaceID already in g_vsCache stays on standin (never splits to ioaccel_vram).
     * - Any IOSurfaceID already in g_ioAccelVramCache stays on ioaccel_vram even when a
     *   later disp=true wrap arrives (never splits to g_vsCache). */
    assert(gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_BGRA, false, false));
    assert(gm_iosurface_prefer_ioaccel_vram(false, GM_SCAN_FOURCC_BGRA, false, false));
    assert(gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_L10R, false, false));
    assert(gm_iosurface_prefer_ioaccel_vram(false, GM_SCAN_FOURCC_L10R, false, false));
    assert(gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_AB30, false, false));
    assert(gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_RGHA, false, false));
    assert(gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_W30R, false, false));
    assert(gm_iosurface_prefer_ioaccel_vram(false, GM_SCAN_FOURCC_RGHA, false, false));
    assert(gm_iosurface_prefer_ioaccel_vram(false, GM_SCAN_FOURCC_W30R, false, false));

    assert(!gm_iosurface_prefer_ioaccel_vram_ex(true, GM_SCAN_FOURCC_RGHA, false, false, true));
    assert(!gm_iosurface_prefer_ioaccel_vram_ex(true, GM_SCAN_FOURCC_W30R, false, false, true));
    assert(gm_iosurface_prefer_ioaccel_vram_ex(true,  GM_SCAN_FOURCC_BGRA, false, false, true));
    assert(gm_iosurface_prefer_ioaccel_vram_ex(true,  GM_SCAN_FOURCC_L10R, false, false, true));
    assert(gm_iosurface_prefer_ioaccel_vram_ex(true,  GM_SCAN_FOURCC_RGHA, false, true, true));

    assert(!gm_iosurface_prefer_ioaccel_vram(false, GM_SCAN_FOURCC_BGRA, true, false));
    assert(!gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_L10R, true, false));
    assert(!gm_iosurface_prefer_ioaccel_vram(false, GM_SCAN_FOURCC_RGHA, true, false));
    assert(!gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_RGHA, true, true));

    assert(gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_RGHA, false, true));
    assert(gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_W30R, false, true));
    assert(gm_iosurface_prefer_ioaccel_vram(true,  GM_SCAN_FOURCC_BGRA, false, true));
    assert(gm_iosurface_prefer_ioaccel_vram(false, GM_SCAN_FOURCC_L10R, false, true));

    /* Fallback standin _vsOwned surfaces must still flush to DRAM on dfSlot == -2 when
     * DisplayPipe owns presentation; ioaccel_vram surfaces never use vs_flush. */
    assert(gm_disp_publish_needs_vs_flush(false, true, 42ull, true));
    assert(!gm_disp_publish_needs_vs_flush(false, true, 42ull, false));
    assert(!gm_disp_publish_needs_vs_flush(false, true, 0ull, true));
    assert(!gm_disp_publish_needs_vs_flush(false, false, 42ull, true));
    assert(!gm_disp_publish_needs_vs_flush(true, true, 42ull, true));

    /* Compute output on a confirmed primary surface presents; clear, blit, unconfirmed
     * compute, and shader-fallback passes remain rejected. */
    assert(rdna4df_should_present(RDNA4DF_W_COMPUTE | RDNA4DF_W_PRIMARY_PLANE, 0, 0) == 1);
    assert(rdna4df_should_present(RDNA4DF_W_COMPUTE | RDNA4DF_W_PRIMARY_PLANE | RDNA4DF_W_SHADER_FALLBACK, 0, 0) == 0);
    assert(rdna4df_should_present(RDNA4DF_W_CLEAR | RDNA4DF_W_PRIMARY_PLANE, 0, 0) == 0);
    assert(rdna4df_should_present(RDNA4DF_W_BLIT | RDNA4DF_W_PRIMARY_PLANE, 0, 0) == 0);
    assert(rdna4df_should_present(RDNA4DF_W_COMPUTE, 0, 1) == 0);
}

int main(void) {
    gm_dispflip_t df;
    gm_dispflip_init(&df, 3u);

    gm_rect_t d0 = { 0, 0, 640, 480 };
    gm_rect_t d1 = { 320, 240, 800, 600 };
    gm_rect_t u = gm_rect_union(d0, d1);
    assert(u.x == 0 && u.y == 0 && u.w == 1120 && u.h == 840);
    gm_rect_t c = gm_rect_clamp(u, 1024, 768);
    assert(c.w == 1024 && c.h == 768);

    /* Acquire 3 slots, verify 4th fails when full, complete 1st -> slot reusable. */
    int s0 = gm_dispflip_acquire_slot(&df, 10u, 1u, &d0);
    int s1 = gm_dispflip_acquire_slot(&df, 10u, 2u, &d1);
    int s2 = gm_dispflip_acquire_slot(&df, 11u, 3u, &d0);
    assert(s0 >= 0 && s1 >= 0 && s2 >= 0);
    assert(gm_dispflip_acquire_slot(&df, 12u, 4u, &d0) < 0);

    /* Superseding older commits for sid 10 marks s0/s1 superseded, leaves sid 11 intact. */
    gm_dispflip_supersede_older(&df, 10u, 5u);
    assert(gm_dispflip_is_superseded(&df, s0));
    assert(gm_dispflip_is_superseded(&df, s1));
    assert(!gm_dispflip_is_superseded(&df, s2));

    /* Write-class filtering & hold wait window checks. */
    assert(rdna4df_draw_bits("GPUPass") == RDNA4DF_W_DRAW_FINAL);
    assert(rdna4df_draw_bits("ColorFillYCbCr") == (RDNA4DF_W_DRAW_OTHER | RDNA4DF_W_DRAW_FILL));
    assert(rdna4df_draw_bits("UberCompositeFragment") == (RDNA4DF_W_DRAW_OTHER | RDNA4DF_W_DRAW_COMP));
    assert(rdna4df_should_present(RDNA4DF_W_PASS | RDNA4DF_W_DRAW_FINAL, 0, 0) == 1);
    assert(rdna4df_should_present(RDNA4DF_W_PASS | RDNA4DF_W_CLEAR, 0, 1) == 0);
    assert(rdna4df_should_present(RDNA4DF_W_PASS | RDNA4DF_W_DRAW_OTHER | RDNA4DF_W_DRAW_FILL, 0, 1) == 0);
    assert(rdna4df_should_present(RDNA4DF_W_BLIT, 0, 1) == 0);
    assert(rdna4df_should_present(RDNA4DF_W_COMPUTE, 0, 1) == 0);
    assert(rdna4df_should_present(RDNA4DF_W_PASS | RDNA4DF_W_DRAW_COMP, 0, 0) == 0);
    assert(rdna4df_should_present(RDNA4DF_W_PASS | RDNA4DF_W_DRAW_COMP, 0, 1) == 1);
    assert(rdna4df_should_present(RDNA4DF_W_PASS | RDNA4DF_W_DRAW_FINAL | RDNA4DF_W_SHADER_FALLBACK, 1, 1) == 0);
    assert(rdna4df_hold_wait_ns(1000000ull, 2000000ull, 3000000ull) == 2000000ull);
    assert(rdna4df_hold_wait_ns(1000000ull, 4500000ull, 3000000ull) == 0ull);
    assert(rdna4df_hold_cap_ns(160000u, GM_DF_HOLD_WINDOW_NS) == GM_DF_HOLD_WINDOW_NS);
    assert(rdna4df_hold_cap_ns(240000u, GM_DF_HOLD_WINDOW_NS) == 2083333ull);
    assert(rdna4df_retry_delay_ns(160000u) == 6250000ull);
    assert(rdna4df_retry_delay_ns(0u) == 16000000ull);
    assert(rdna4df_acquire_retry_delay_ns(240000u) == 50000000ull);
    assert(rdna4df_acquire_retry_delay_ns(160000u) == 50000000ull);
    assert(rdna4df_acquire_retry_delay_ns(0u) == 50000000ull);
    assert((uint64_t)GM_SCAN_MAX_TRANSIENT_ACQUIRE * rdna4df_acquire_retry_delay_ns(240000u) >=
           UINT64_C(3000000000));

    /* Retry cap exhaustion at GM_DF_RETRY_CAP. */
    for (uint32_t i = 0u; i < GM_DF_RETRY_CAP; ++i) {
        assert(gm_dispflip_retry_slot(&df, s2));
    }
    assert(!gm_dispflip_retry_slot(&df, s2));

    gm_dispflip_complete_slot(&df, s0);
    int s3 = gm_dispflip_acquire_slot(&df, 12u, 4u, &d0);
    assert(s3 == s0);

    /* Adaptive Present Hold: decays to disarmed after 8 consecutive single-pass frames,
     * then re-arms immediately on COMP arrival within 3.0 ms window. */
    uint64_t t = 10000000ull;
    for (uint32_t i = 0u; i < GM_DF_HOLD_ADAPT_DECAY; ++i) {
        gm_dispflip_note_frame(&df, false, t);
        t += 10000000ull;
    }
    assert(!df.hold_armed);
    gm_dispflip_note_frame(&df, true, df.last_single_submit_ns + 1000000ull);
    assert(df.hold_armed);

    gm_dispflip_complete_slot(&df, s1);
    gm_dispflip_complete_slot(&df, s2);
    gm_dispflip_complete_slot(&df, s3);
    gm_dispflip_destroy(&df);

    /* Native garnet_display_commits.h shim integration. */
    rdna4df_t st;
    rdna4df_init(&st, 4u);
    rdna4df_activate(&st, 1);
    st.inflight[0] = 1; st.sub_sid[0] = 7u; st.sub_commit[0] = 10u;
    st.retry_slot = 1; st.retry_sid = 7u; st.retry_commit = 11u;
    rdna4dc_commit_invalidate(&st, 7u, 15u);
    assert(st.commit_sup[0] == 1 && st.retry_slot == -1 && st.retry_dropped == 1u);
    gm_dispflip_destroy(&st.core);

    test_scanout_flip_state_and_fallbacks();
    test_shared_primary_across_modeset();
    test_authoritative_ioaccel_display_routing();

    /* Hold-slot reclamation: newer commit for same sid immediately frees older held slot,
     * bumps slot_retry_gen to disarm waking hold task, and leaves other sids/non-held busy slots intact. */
    bool h_busy[3] = { true, true, true };
    bool h_hold[3] = { true, true, false };
    uint32_t h_sid[3] = { 100u, 200u, 100u };
    uint64_t h_ser[3] = { 50ull, 51ull, 52ull };
    uint64_t h_gen[3] = { 7ull, 8ull, 9ull };
    uint32_t reclaimed = gm_scanout_reclaim_superseded_hold_slots(
        h_busy, h_hold, h_sid, h_ser, h_gen, 3u, 100u, 55ull);
    assert(reclaimed == 1u);
    assert(!h_busy[0] && !h_hold[0] && h_sid[0] == 0u && h_ser[0] == 0ull && h_gen[0] == 8ull);
    assert(h_busy[1] && h_hold[1] && h_sid[1] == 200u && h_ser[1] == 51ull && h_gen[1] == 8ull);
    assert(h_busy[2] && !h_hold[2] && h_gen[2] == 9ull);
    /* Equal or older serial must NOT reclaim. */
    assert(gm_scanout_reclaim_superseded_hold_slots(
        h_busy, h_hold, h_sid, h_ser, h_gen, 3u, 200u, 51ull) == 0u);
    assert(h_busy[1] && h_hold[1]);

    printf("PASS test-dispflip\n");
    return 0;
}
