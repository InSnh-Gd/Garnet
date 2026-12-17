/*
 * test-pipeline-fallback.c - C11 behavioral tests for WindowServer
 * hot-swap fallback state machine (gm_hotswap_entry_t / core/gm_shader_cache.h).
 */
#include "core/gm_shader_cache.h"

#include <assert.h>
#include <stdio.h>

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    /* 1. Happy path: fallback -> min_age gate -> building -> swapped -> refcnt retire. */
    gm_hotswap_entry_t e;
    gm_hs_init(&e, 0xA001u, 1000u);
    assert(e.st == GM_HS_FALLBACK);
    assert(gm_hs_acquire(&e) == 0xA001u);

    /* Before min_age_ns: does not start build. */
    assert(!gm_hs_tick(&e, 1000u + 100000000ull, true, true));
    /* Past min_age_ns with SPV+meta ready: transitions to BUILDING. */
    assert(gm_hs_tick(&e, 1000u + 600000000ull, true, true));
    assert(e.st == GM_HS_BUILDING);

    /* Complete build -> atomic handle swap; old fallback held until last reader releases. */
    assert(gm_hs_build_done(&e, true, 0xB002u, 1000u + 700000000ull));
    assert(e.st == GM_HS_SWAPPED);
    assert(gm_hs_acquire(&e) == 0xB002u);

    uintptr_t retired = 0u;
    assert(!gm_hs_release(&e, &retired));
    assert(retired == 0u);
    assert(gm_hs_release(&e, &retired));
    assert(retired == 0xA001u);

    /* 2. Max attempts exhaustion transitions to GAVEUP cleanly. */
    gm_hotswap_entry_t fail_e;
    gm_hs_init(&fail_e, 0xC003u, 0u);
    uint64_t t = 1000000000ull;
    for (uint32_t i = 0u; i < GM_HS_MAX_ATTEMPTS; ++i) {
        assert(gm_hs_tick(&fail_e, t, true, true));
        assert(fail_e.st == GM_HS_BUILDING);
        assert(!gm_hs_build_done(&fail_e, false, 0u, t + 1000u));
        t += 2000000000ull;
    }
    assert(fail_e.st == GM_HS_GAVEUP);
    assert(!gm_hs_tick(&fail_e, t + 5000000000ull, true, true));

    printf("PASS test-pipeline-fallback\n");
    return 0;
}
