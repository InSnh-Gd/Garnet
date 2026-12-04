/*
 * test-occ.c - Clean-room C11 behavioral tests for gm_occ_t occlusion query
 * pool state machine: Boolean vs Counting modes, alignment/bounds validation,
 * query-slot exhaustion transitioning to dead state, and resolve semantics.
 */
#include "core/gm_render_compute_encode.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    /* Unaligned or OOB offset rejected cleanly. */
    gm_occ_t bad;
    gm_occ_init(&bad, 64u);
    assert(!gm_occ_set(&bad, GM_VIS_MODE_BOOLEAN, 4u));
    gm_occ_init(&bad, 64u);
    assert(!gm_occ_set(&bad, GM_VIS_MODE_BOOLEAN, 64u));

    /* 1. Basic Boolean + Counting lifecycle & resolve. */
    gm_occ_t o;
    gm_occ_init(&o, 64u);

    assert(gm_occ_set(&o, GM_VIS_MODE_BOOLEAN, 0u));
    uint32_t q0 = 99u;
    assert(gm_occ_on_draw(&o, &q0) && q0 == 0u);
    /* Second draw while query is already open must signal UINT32_MAX (no duplicate vkCmdBeginQuery). */
    uint32_t q0_cont = 0u;
    assert(gm_occ_on_draw(&o, &q0_cont) && q0_cont == UINT32_MAX);
    assert(gm_occ_end(&o, &q0) && q0 == 0u);

    assert(gm_occ_set(&o, GM_VIS_MODE_COUNTING, 8u));
    uint32_t q1 = 99u;
    assert(gm_occ_on_draw(&o, &q1) && q1 == 1u);
    assert(gm_occ_end(&o, &q1) && q1 == 1u);
    /* Second Counting interval targeting the same offset accumulates. */
    assert(gm_occ_set(&o, GM_VIS_MODE_COUNTING, 8u));
    uint32_t q2 = 99u;
    assert(gm_occ_on_draw(&o, &q2) && q2 == 2u);
    assert(gm_occ_end(&o, &q2) && q2 == 2u);

    assert(gm_occ_set(&o, GM_VIS_MODE_DISABLED, 0u));
    assert(!gm_occ_on_draw(&o, &q1));

    uint64_t raw[3] = { 999u, 37u, 15u };
    uint64_t dst[8] = { 0 };
    gm_occ_resolve(&o, raw, dst, 8u);
    assert(dst[0] == 1u && dst[1] == 52u);

    /* 2. Exhausting GM_OCC_MAX_QUERIES transitions cleanly to dead state. */
    gm_occ_t ex;
    gm_occ_init(&ex, 8192u);
    for (uint32_t i = 0u; i < GM_OCC_MAX_QUERIES; ++i) {
        assert(gm_occ_set(&ex, GM_VIS_MODE_COUNTING, (uint64_t)i * 8u));
        uint32_t qi = 0u;
        assert(gm_occ_on_draw(&ex, &qi) && qi == i);
        assert(gm_occ_end(&ex, &qi));
    }
    assert(!ex.dead);
    assert(!gm_occ_set(&ex, GM_VIS_MODE_COUNTING, 0u));
    assert(ex.dead);

    printf("PASS test-occ\n");
    return 0;
}
