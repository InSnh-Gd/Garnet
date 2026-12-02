/*
 * test-counters-amp.c - Clean-room C11 behavioral tests for garnet_counters.h:
 * counter sampling point gating, descriptor validation, sample-index & range
 * bounds, 64x64->128 tick-to-ns conversion without overflow, and availability
 * pair resolution.
 */
#include "garnet_counters.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    /* 1. Sampling point gating against Metal 3 timestamp caps. */
    rdna4dc_metal3_caps caps = { 0 };
    assert(!rdna4cnt_supports_sampling_point(&caps, RDNA4CNT_SP_STAGE));
    caps.timestamp_supported = 1;
    caps.timestamp_valid_bits = 64u;
    caps.timestamp_period_ns = 10.0f;
    assert(rdna4cnt_supports_sampling_point(&caps, RDNA4CNT_SP_STAGE));
    assert(rdna4cnt_supports_sampling_point(&caps, RDNA4CNT_SP_DRAW));
    assert(rdna4cnt_supports_sampling_point(&caps, RDNA4CNT_SP_DISPATCH));
    assert(rdna4cnt_supports_sampling_point(&caps, RDNA4CNT_SP_BLIT));
    assert(!rdna4cnt_supports_sampling_point(&caps, RDNA4CNT_SP_TILE_DISPATCH));

    /* 2. Descriptor validation (Shared/Private allowed, Managed/Memoryless rejected, bounds). */
    const char *why = NULL;
    assert(rdna4cnt_validate_desc(16u, RDNA4CNT_STORAGE_SHARED, &why) == RDNA4CNT_DESC_OK);
    assert(rdna4cnt_validate_desc(16u, RDNA4CNT_STORAGE_PRIVATE, &why) == RDNA4CNT_DESC_OK);
    assert(rdna4cnt_validate_desc(16u, RDNA4CNT_STORAGE_MANAGED, &why) == RDNA4CNT_DESC_INVALID);
    assert(rdna4cnt_validate_desc(0u, RDNA4CNT_STORAGE_SHARED, &why) == RDNA4CNT_DESC_INVALID);
    assert(rdna4cnt_validate_desc(RDNA4CNT_MAX_SAMPLES + 1u, RDNA4CNT_STORAGE_SHARED, &why) == RDNA4CNT_DESC_OOM);

    /* 3. Index, pass-index (DONT_SAMPLE sentinel), range, and CPU resolve gating. */
    assert(rdna4cnt_index_ok(32u, 0u) && rdna4cnt_index_ok(32u, 31u) && !rdna4cnt_index_ok(32u, 32u));
    assert(rdna4cnt_pass_index_ok(32u, RDNA4CNT_DONT_SAMPLE));
    assert(rdna4cnt_range_ok(32u, 16u, 16u) && !rdna4cnt_range_ok(32u, 16u, 17u));
    assert(rdna4cnt_resolve_cpu_allowed(RDNA4CNT_STORAGE_SHARED));
    assert(!rdna4cnt_resolve_cpu_allowed(RDNA4CNT_STORAGE_PRIVATE));

    /* 4. Pool state bitmap tracking & exact tick->ns resolution. */
    rdna4cnt_pool_state st;
    assert(rdna4cnt_pool_init(&st, 64u, RDNA4CNT_STORAGE_SHARED, 64u, 10.0));
    assert(rdna4cnt_slot_mark_sampled(&st, 5u));
    assert(rdna4cnt_slot_mark_sampled(&st, 63u));
    assert(rdna4cnt_slot_sampled_count(&st) == 2u);
    assert(rdna4cnt_slot_clear(&st, 5u));
    assert(rdna4cnt_slot_sampled_count(&st) == 1u);

    uint64_t raw[6] = { 100u, 1u, 250u, 0u, UINT64_MAX, 1u };
    uint64_t out[3] = { 0 };
    rdna4cnt_resolve_pairs(raw, 3u, 64u, 10.0, out);
    assert(out[0] == 1000u);
    assert(out[1] == RDNA4CNT_ERROR_VALUE); /* Unavailable */
    assert(out[2] == RDNA4CNT_MAX_VALID_NS); /* Saturated, never collides with ERROR_VALUE */

    rdna4cnt_pool_destroy(&st);
    printf("PASS test-counters-amp\n");
    return 0;
}
