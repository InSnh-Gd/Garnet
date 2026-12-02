/*
 * test-dispflip.c - Clean-room C11 behavioral tests for gm_dispflip_t:
 * multi-slot scanout acquire/retry/supersede/complete, damage-rect union/clamp,
 * adaptive Present Hold decay after 8 single-pass frames and COMP re-arm, and
 * display-commit invalidation via garnet_display_commits.h.
 */
#include "core/gm_surface_display.h"
#include "garnet_display_commits.h"

#include <assert.h>
#include <stdio.h>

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
    assert(df.superseded[s0] && df.superseded[s1] && !df.superseded[s2]);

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

    printf("PASS test-dispflip\n");
    return 0;
}
