/*
 * test-core-hazard.c - ASan+UBSan unit tests for core/gm_hazard per-CB resource hazard tracker.
 */
#include "core/gm_hazard.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static gm_hazard_access_t make_buf(uint64_t res_id, bool is_write) {
    gm_hazard_access_t a;
    memset(&a, 0, sizeof(a));
    a.res_id = res_id;
    a.hazard_mode = GM_HAZARD_DEFAULT;
    a.heap_mode = GM_HAZARD_DEFAULT;
    a.is_write = is_write;
    return a;
}

static void test_disjoint_and_rar(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);
    assert(t.gen == 1ull);

    /* Dispatch 1: read A(1), write B(2) */
    gm_hazard_access_t a1[2] = { make_buf(1, false), make_buf(2, true) };
    gm_hazard_dispatch_t d1 = { .accesses = a1, .count = 2 };
    assert(!gm_hazard_evaluate_and_record(&t, &d1));
    assert(t.gen == 1ull);

    /* Dispatch 2: read A(1) (RAR), write C(3) (disjoint) -> 0 barrier! */
    gm_hazard_access_t a2[2] = { make_buf(1, false), make_buf(3, true) };
    gm_hazard_dispatch_t d2 = { .accesses = a2, .count = 2 };
    assert(!gm_hazard_evaluate_and_record(&t, &d2));
    assert(t.gen == 1ull);
    assert(t.barriers_emitted == 0ull);
    assert(t.barriers_elided == 1ull);

    /* Dispatch 3: read D(4), write E(5) (completely disjoint) -> 0 barrier! */
    gm_hazard_access_t a3[2] = { make_buf(4, false), make_buf(5, true) };
    gm_hazard_dispatch_t d3 = { .accesses = a3, .count = 2 };
    assert(!gm_hazard_evaluate_and_record(&t, &d3));
    assert(t.gen == 1ull);
    assert(t.barriers_emitted == 0ull);
    assert(t.barriers_elided == 2ull);

    gm_hazard_destroy(&t);
}

static void test_raw_war_waw_and_gen_advance(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);

    /* RAW: write 10 -> read 10 -> barrier + gen advance */
    gm_hazard_access_t w10 = make_buf(10, true);
    gm_hazard_access_t r10 = make_buf(10, false);
    gm_hazard_dispatch_t dw10 = { .accesses = &w10, .count = 1 };
    gm_hazard_dispatch_t dr10 = { .accesses = &r10, .count = 1 };

    assert(!gm_hazard_evaluate_and_record(&t, &dw10));
    assert(t.gen == 1ull);
    assert(gm_hazard_evaluate_and_record(&t, &dr10));
    assert(t.gen == 2ull);
    assert(t.barriers_emitted == 1ull);

    /* Subsequent RAR on 10 in gen 2 -> 0 barrier */
    assert(!gm_hazard_evaluate_and_record(&t, &dr10));
    assert(t.gen == 2ull);

    /* WAR: read 10 in gen 2 -> write 10 -> barrier + gen advance to 3 */
    assert(gm_hazard_evaluate_and_record(&t, &dw10));
    assert(t.gen == 3ull);
    assert(t.barriers_emitted == 2ull);

    /* WAW: write 10 in gen 3 -> write 10 -> barrier + gen advance to 4 */
    assert(gm_hazard_evaluate_and_record(&t, &dw10));
    assert(t.gen == 4ull);
    assert(t.barriers_emitted == 3ull);

    /* Explicit full barrier clears gen 4 -> gen 5; read 10 needs 0 barrier */
    gm_hazard_on_barrier(&t, true);
    assert(t.gen == 5ull);
    assert(!gm_hazard_evaluate_and_record(&t, &dr10));
    assert(t.gen == 5ull);

    gm_hazard_destroy(&t);
}

static void test_suballoc_memory_ranges(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);

    const uint64_t shared_mem = UINT64_C(0xCAFE0000);

    /* Two distinct buffers sub-allocated on the SAME VkDeviceMemory at disjoint offsets */
    gm_hazard_access_t b1 = make_buf(101, true);
    b1.mem_id = shared_mem;
    b1.mem_offset = 0u;
    b1.mem_size = 4096u;

    gm_hazard_access_t b2 = make_buf(102, true);
    b2.mem_id = shared_mem;
    b2.mem_offset = 4096u;
    b2.mem_size = 4096u;

    gm_hazard_dispatch_t d1 = { .accesses = &b1, .count = 1 };
    gm_hazard_dispatch_t d2 = { .accesses = &b2, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &d1));
    assert(!gm_hazard_evaluate_and_record(&t, &d2)); /* disjoint -> 0 barrier */
    assert(t.gen == 1ull);

    /* Third distinct buffer overlapping b1 [2048, 6144) on same VkDeviceMemory -> RAW barrier! */
    gm_hazard_access_t b3 = make_buf(103, false);
    b3.mem_id = shared_mem;
    b3.mem_offset = 2048u;
    b3.mem_size = 4096u;
    gm_hazard_dispatch_t d3 = { .accesses = &b3, .count = 1 };
    assert(gm_hazard_evaluate_and_record(&t, &d3));
    assert(t.gen == 2ull);

    /* Overlapping reads on same VkDeviceMemory (RAR) -> 0 barrier! */
    gm_hazard_access_t b4 = make_buf(104, false);
    b4.mem_id = shared_mem;
    b4.mem_offset = 3072u;
    b4.mem_size = 2048u;
    gm_hazard_dispatch_t d4 = { .accesses = &b4, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &d4));
    assert(t.gen == 2ull);

    /* Overlapping write after read (WAR) -> barrier! */
    b4.is_write = true;
    assert(gm_hazard_evaluate_and_record(&t, &d4));
    assert(t.gen == 3ull);

    /* Overflow-safe interval helper checks */
    assert(gm_hazard_ranges_overlap(UINT64_MAX - 10ull, 20ull, UINT64_MAX - 5ull, 10ull));
    assert(!gm_hazard_ranges_overlap(0ull, 4096ull, 4096ull, 4096ull));
    assert(gm_hazard_ranges_overlap(4096ull, 0ull, 0ull, 64ull)); /* size==0 -> conservative whole range */

    gm_hazard_destroy(&t);
}

static void test_heap_aliasing(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);

    const uint64_t heap_tracked = UINT64_C(0xBEEF0001);
    const uint64_t heap_untracked = UINT64_C(0xBEEF0002);

    /* 1. Placement heap (tracked): disjoint non-aliasable offsets -> 0 barrier */
    gm_hazard_access_t h1 = make_buf(201, true);
    h1.heap_id = heap_tracked;
    h1.heap_mode = GM_HAZARD_TRACKED;
    h1.heap_offset = 0u;
    h1.heap_size = 4096u;

    gm_hazard_access_t h2 = make_buf(202, false);
    h2.heap_id = heap_tracked;
    h2.heap_mode = GM_HAZARD_TRACKED;
    h2.heap_offset = 4096u;
    h2.heap_size = 4096u;

    gm_hazard_dispatch_t dh1 = { .accesses = &h1, .count = 1 };
    gm_hazard_dispatch_t dh2 = { .accesses = &h2, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &dh1));
    assert(!gm_hazard_evaluate_and_record(&t, &dh2));
    assert(t.gen == 1ull);

    /* 2. Placement heap (tracked): overlapping range -> barrier */
    gm_hazard_access_t h3 = make_buf(203, false);
    h3.heap_id = heap_tracked;
    h3.heap_mode = GM_HAZARD_TRACKED;
    h3.heap_offset = 1024u;
    h3.heap_size = 2048u;
    gm_hazard_dispatch_t dh3 = { .accesses = &h3, .count = 1 };
    assert(gm_hazard_evaluate_and_record(&t, &dh3));
    assert(t.gen == 2ull);

    /* 3. Aliasable resource (makeAliasable) on same tracked heap -> barrier even at disjoint offset */
    gm_hazard_access_t h4 = make_buf(204, true);
    h4.heap_id = heap_tracked;
    h4.heap_mode = GM_HAZARD_TRACKED;
    h4.heap_offset = 8192u;
    h4.heap_size = 4096u;
    h4.aliasable = true;
    gm_hazard_dispatch_t dh4 = { .accesses = &h4, .count = 1 };
    assert(gm_hazard_evaluate_and_record(&t, &dh4)); /* WAR against h3 in gen 2 */
    assert(t.gen == 3ull);

    gm_hazard_access_t h5 = make_buf(205, false);
    h5.heap_id = heap_tracked;
    h5.heap_mode = GM_HAZARD_TRACKED;
    h5.heap_offset = 16384u;
    h5.heap_size = 4096u;
    gm_hazard_dispatch_t dh5 = { .accesses = &h5, .count = 1 };
    assert(gm_hazard_evaluate_and_record(&t, &dh5)); /* RAW against aliasable h4 in gen 3 */
    assert(t.gen == 4ull);

    /* 4. Whole-heap conservative (heap_size == 0) -> barrier */
    gm_hazard_access_t h6 = make_buf(206, true);
    h6.heap_id = heap_tracked;
    h6.heap_mode = GM_HAZARD_TRACKED;
    h6.heap_size = 0u;
    gm_hazard_dispatch_t dh6 = { .accesses = &h6, .count = 1 };
    assert(gm_hazard_evaluate_and_record(&t, &dh6)); /* WAR against h5 in gen 4 */
    assert(t.gen == 5ull);

    /* 5. Untracked heap with DEFAULT resources -> inherits untracked -> 0 automatic barrier */
    gm_hazard_on_barrier(&t, true);
    const uint64_t g_before = t.gen;
    gm_hazard_access_t u1 = make_buf(301, true);
    u1.heap_id = heap_untracked;
    u1.heap_mode = GM_HAZARD_UNTRACKED;
    u1.hazard_mode = GM_HAZARD_DEFAULT;
    gm_hazard_access_t u2 = make_buf(301, false);
    u2.heap_id = heap_untracked;
    u2.heap_mode = GM_HAZARD_UNTRACKED;
    u2.hazard_mode = GM_HAZARD_DEFAULT;
    gm_hazard_dispatch_t du1 = { .accesses = &u1, .count = 1 };
    gm_hazard_dispatch_t du2 = { .accesses = &u2, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &du1));
    assert(!gm_hazard_evaluate_and_record(&t, &du2));
    assert(t.gen == g_before);

    gm_hazard_destroy(&t);
}

static void test_untracked_mode(void) {
    assert(gm_hazard_is_tracked(GM_HAZARD_DEFAULT, false, GM_HAZARD_DEFAULT) == true);
    assert(gm_hazard_is_tracked(GM_HAZARD_TRACKED, false, GM_HAZARD_DEFAULT) == true);
    assert(gm_hazard_is_tracked(GM_HAZARD_UNTRACKED, false, GM_HAZARD_DEFAULT) == false);
    assert(gm_hazard_is_tracked(GM_HAZARD_DEFAULT, true, GM_HAZARD_UNTRACKED) == false);
    assert(gm_hazard_is_tracked(GM_HAZARD_DEFAULT, true, GM_HAZARD_TRACKED) == true);
    assert(gm_hazard_is_tracked(GM_HAZARD_TRACKED, true, GM_HAZARD_UNTRACKED) == true);
    assert(gm_hazard_is_tracked(GM_HAZARD_UNTRACKED, true, GM_HAZARD_TRACKED) == false);

    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);

    gm_hazard_access_t uw = make_buf(401, true);
    uw.hazard_mode = GM_HAZARD_UNTRACKED;
    gm_hazard_access_t ur = make_buf(401, false);
    ur.hazard_mode = GM_HAZARD_UNTRACKED;

    gm_hazard_dispatch_t duw = { .accesses = &uw, .count = 1 };
    gm_hazard_dispatch_t dur = { .accesses = &ur, .count = 1 };

    /* Untracked RAW, WAR, WAW all produce 0 automatic barriers */
    assert(!gm_hazard_evaluate_and_record(&t, &duw));
    assert(!gm_hazard_evaluate_and_record(&t, &dur));
    assert(!gm_hazard_evaluate_and_record(&t, &duw));
    assert(!gm_hazard_evaluate_and_record(&t, &duw));
    assert(t.gen == 1ull);
    assert(t.barriers_emitted == 0ull);

    /* Explicit barrier still advances generation cleanly */
    gm_hazard_on_barrier(&t, true);
    assert(t.gen == 2ull);

    gm_hazard_destroy(&t);
}

static void test_wild_bda_fallback(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);

    gm_hazard_access_t r1 = make_buf(501, false);
    gm_hazard_access_t w1 = make_buf(502, true);
    gm_hazard_dispatch_t dr1 = { .accesses = &r1, .count = 1 };
    gm_hazard_dispatch_t dw1 = { .accesses = &w1, .count = 1 };
    gm_hazard_dispatch_t dwild_r = { .wild_read = true };
    gm_hazard_dispatch_t dwild_w = { .wild_write = true };

    /* Tracked read -> wild_read: 0 barrier (RAR) */
    assert(!gm_hazard_evaluate_and_record(&t, &dr1));
    assert(!gm_hazard_evaluate_and_record(&t, &dwild_r));
    assert(t.gen == 1ull);

    /* Prior wild_read -> tracked write: WAR barrier */
    assert(gm_hazard_evaluate_and_record(&t, &dw1));
    assert(t.gen == 2ull);

    /* Prior tracked write -> wild_read: RAW barrier */
    assert(gm_hazard_evaluate_and_record(&t, &dwild_r));
    assert(t.gen == 3ull);

    /* Prior wild_read -> wild_write: WAR barrier */
    assert(gm_hazard_evaluate_and_record(&t, &dwild_w));
    assert(t.gen == 4ull);

    /* Prior wild_write -> tracked read: RAW barrier */
    assert(gm_hazard_evaluate_and_record(&t, &dr1));
    assert(t.gen == 5ull);
    assert(t.wild_barriers >= 3ull);

    gm_hazard_destroy(&t);
}

static void test_kill_switch_conservative_mode(void) {
    assert(gm_hazard_env_enabled(NULL) == true);
    assert(gm_hazard_env_enabled("") == true);
    assert(gm_hazard_env_enabled("1") == true);
    assert(gm_hazard_env_enabled("0") == false);

    gm_hazard_tracker_t t;
    gm_hazard_init(&t, gm_hazard_env_enabled("0"));
    assert(!t.enabled);

    /* Disjoint buffers STILL trigger barrier on 2nd dispatch when GARNET_HAZARD_TRACK=0 */
    gm_hazard_access_t a1 = make_buf(601, true);
    gm_hazard_access_t a2 = make_buf(602, true);
    gm_hazard_dispatch_t d1 = { .accesses = &a1, .count = 1 };
    gm_hazard_dispatch_t d2 = { .accesses = &a2, .count = 1 };

    assert(!gm_hazard_evaluate_and_record(&t, &d1));
    assert(t.gen == 1ull);
    assert(gm_hazard_evaluate_and_record(&t, &d2));
    assert(t.gen == 2ull);
    assert(t.barriers_emitted == 1ull);

    /* Explicit barrier resets conservative pending state */
    gm_hazard_on_barrier(&t, true);
    assert(t.gen == 3ull);
    assert(!gm_hazard_evaluate_and_record(&t, &d1));
    assert(t.gen == 3ull);

    gm_hazard_destroy(&t);
}

static void test_growth_and_o1_clear_and_range_cap(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);

    /* Force resource hash table growth beyond GM_HAZARD_INLINE_RES_CAP (128 -> 256 -> 512) */
    for (uint64_t id = 1000; id < 1300; ++id) {
        gm_hazard_access_t w = make_buf(id, true);
        gm_hazard_dispatch_t d = { .accesses = &w, .count = 1 };
        assert(!gm_hazard_evaluate_and_record(&t, &d));
    }
    assert(t.res_cap > GM_HAZARD_INLINE_RES_CAP);
    assert(t.gen == 1ull);

    /* Reading the very first inserted buffer must still trigger RAW barrier */
    gm_hazard_access_t r1000 = make_buf(1000, false);
    gm_hazard_dispatch_t dr1000 = { .accesses = &r1000, .count = 1 };
    assert(gm_hazard_evaluate_and_record(&t, &dr1000));
    assert(t.gen == 2ull);

    /* After generation advance, reading any prior gen-1 buffer needs 0 barrier */
    gm_hazard_access_t r1299 = make_buf(1299, false);
    gm_hazard_dispatch_t dr1299 = { .accesses = &r1299, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &dr1299));
    assert(t.gen == 2ull);

    /* Overflowing GM_HAZARD_MAX_ACTIVE_RANGES fails closed to wild_write */
    gm_hazard_on_barrier(&t, true);
    const uint64_t g_cap = t.gen;
    for (uint32_t i = 0u; i < GM_HAZARD_MAX_ACTIVE_RANGES + 4u; ++i) {
        gm_hazard_access_t s = make_buf(5000ull + i, true);
        s.mem_id = UINT64_C(0x99990000);
        s.mem_offset = (uint64_t)i * 64ull;
        s.mem_size = 64ull;
        gm_hazard_dispatch_t ds = { .accesses = &s, .count = 1 };
        if (i <= GM_HAZARD_MAX_ACTIVE_RANGES) {
            assert(!gm_hazard_evaluate_and_record(&t, &ds));
        } else {
            /* Once range table overflowed to wild_write, subsequent tracked access triggers barrier */
            assert(gm_hazard_evaluate_and_record(&t, &ds));
            break;
        }
    }
    assert(t.gen == g_cap + 1ull);

    gm_hazard_destroy(&t);
}

static gm_hazard_access_t make_indirect_buf(uint64_t res_id) {
    gm_hazard_access_t a = make_buf(res_id, false);
    a.is_indirect = true;
    return a;
}

static void test_indirect_hazard_preserved_across_direct_barrier(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);
    assert(t.gen == 1ull && t.indirect_gen == 1ull && !t.indirect_saturated);

    /* 1. Write X(701) and Y(702) in gen=1, indirect_gen=1. */
    gm_hazard_access_t wxy[2] = { make_buf(701, true), make_buf(702, true) };
    gm_hazard_dispatch_t dwxy = { .accesses = wxy, .count = 2 };
    assert(!gm_hazard_evaluate_and_record(&t, &dwxy));
    assert(t.gen == 1ull && t.indirect_gen == 1ull);

    /* 2. Direct Read Y(702) triggers direct compute barrier: advances gen only, preserves indirect_gen. */
    gm_hazard_access_t ry = make_buf(702, false);
    gm_hazard_dispatch_t dry = { .accesses = &ry, .count = 1 };
    assert(gm_hazard_evaluate_and_record(&t, &dry));
    assert(t.gen == 2ull);
    assert(t.indirect_gen == 1ull);

    /* 3. Indirect dispatch with unwritten indirect buffer Z(703) + shader Read Y(702) needs 0 barrier:
     * Y was already synced for COMPUTE_SHADER by direct barrier, Z was never written. */
    gm_hazard_access_t ind_z_ry[2] = { make_indirect_buf(703), make_buf(702, false) };
    gm_hazard_dispatch_t d_ind_z = { .accesses = ind_z_ry, .count = 2, .indirect = true };
    assert(!gm_hazard_needs_barrier(&t, &d_ind_z));

    /* 4. Indirect dispatch reading X(701) MUST require barrier across the direct barrier! */
    gm_hazard_access_t ind_x = make_indirect_buf(701);
    gm_hazard_dispatch_t d_ind_x = { .accesses = &ind_x, .count = 1, .indirect = true };
    assert(gm_hazard_needs_barrier(&t, &d_ind_x));

    /* 5. Targeted indirect barrier (covers_indirect == false) advances gen only so sibling
     * indirect buffer Y(702) still requires its own targeted DRAW_INDIRECT barrier. */
    gm_hazard_on_barrier(&t, false);
    assert(t.gen == 3ull && t.indirect_gen == 1ull);
    gm_hazard_record_dispatch(&t, &d_ind_x);

    gm_hazard_access_t ind_y = make_indirect_buf(702);
    gm_hazard_dispatch_t d_ind_y = { .accesses = &ind_y, .count = 1, .indirect = true };
    assert(gm_hazard_needs_barrier(&t, &d_ind_y));

    /* 6. Global indirect / full barrier advances BOTH gen and indirect_gen, clearing X and Y. */
    gm_hazard_on_barrier(&t, true);
    assert(t.gen == 4ull && t.indirect_gen == 2ull);
    assert(!gm_hazard_needs_barrier(&t, &d_ind_x));
    assert(!gm_hazard_needs_barrier(&t, &d_ind_y));

    /* 7. Write X -> direct-only barrier (any_dispatch_gen != gen!) -> Indirect(X) & ICB both trigger. */
    gm_hazard_access_t wx = make_buf(701, true);
    gm_hazard_dispatch_t dwx = { .accesses = &wx, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &dwx));
    gm_hazard_on_barrier(&t, false);
    assert(t.any_dispatch_gen != t.gen);
    assert(gm_hazard_needs_barrier(&t, &d_ind_x));
    gm_hazard_dispatch_t icb = { .wild_read = true, .wild_write = true, .indirect = true };
    assert(gm_hazard_needs_barrier(&t, &icb));
    assert(gm_hazard_evaluate_and_record(&t, &icb));
    assert(t.indirect_gen == 3ull);
    assert(t.indirect_saturated); /* icb.wild_write saturated the new indirect_gen */

    gm_hazard_destroy(&t);

    /* 8. Kill-switch GARNET_HAZARD_TRACK=0 still requires indirect barrier after direct barrier. */
    gm_hazard_init(&t, false);
    assert(!gm_hazard_evaluate_and_record(&t, &dwx));
    gm_hazard_on_barrier(&t, false);
    assert(!gm_hazard_needs_barrier(&t, &dry));
    assert(gm_hazard_needs_barrier(&t, &d_ind_x));
    gm_hazard_on_barrier(&t, true);
    assert(!gm_hazard_needs_barrier(&t, &d_ind_x));
    gm_hazard_destroy(&t);
}

static void test_indirect_saturation_wild_and_overflow(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);

    gm_hazard_access_t ind_any = make_indirect_buf(801);
    gm_hazard_dispatch_t d_ind = { .accesses = &ind_any, .count = 1, .indirect = true };

    /* 1. wild_write saturates indirect_gen and survives direct compute barriers. */
    gm_hazard_dispatch_t dwild = { .wild_write = true };
    assert(!gm_hazard_evaluate_and_record(&t, &dwild));
    assert(t.indirect_saturated);
    gm_hazard_on_barrier(&t, false);
    assert(t.indirect_saturated);
    assert(gm_hazard_needs_barrier(&t, &d_ind));

    /* Global indirect/full barrier clears indirect_saturated. */
    gm_hazard_on_barrier(&t, true);
    assert(!t.indirect_saturated);
    assert(!gm_hazard_needs_barrier(&t, &d_ind));

    /* 2. External non-compute saturation persists across direct barriers until full barrier. */
    gm_hazard_mark_indirect_saturated(&t);
    gm_hazard_on_barrier(&t, false);
    assert(t.indirect_saturated);
    assert(gm_hazard_needs_barrier(&t, &d_ind));
    gm_hazard_on_barrier(&t, true);
    assert(!t.indirect_saturated);
    assert(!gm_hazard_needs_barrier(&t, &d_ind));

    /* 3. Overflowing indirect_mem_ranges across direct barriers sets indirect_saturated = true. */
    for (uint32_t i = 0u; i <= GM_HAZARD_MAX_ACTIVE_RANGES; ++i) {
        gm_hazard_access_t w = make_buf(9000ull + i, true);
        w.mem_id = UINT64_C(0x77770000);
        w.mem_offset = (uint64_t)i * 64ull;
        w.mem_size = 64ull;
        gm_hazard_dispatch_t dw = { .accesses = &w, .count = 1 };
        gm_hazard_record_dispatch(&t, &dw);
        /* Direct barrier resets direct mem_ranges while indirect_mem_ranges accumulates writes. */
        gm_hazard_on_barrier(&t, false);
    }
    assert(t.indirect_saturated);
    assert(gm_hazard_needs_barrier(&t, &d_ind));
    gm_hazard_on_barrier(&t, true);
    assert(!t.indirect_saturated);
    assert(!gm_hazard_needs_barrier(&t, &d_ind));

    /* 4. Table growth across direct barriers preserves indirect write marks. */
    for (uint64_t id = 20000; id < 20300; ++id) {
        gm_hazard_access_t w = make_buf(id, true);
        gm_hazard_dispatch_t dw = { .accesses = &w, .count = 1 };
        gm_hazard_record_dispatch(&t, &dw);
        gm_hazard_on_barrier(&t, false);
    }
    assert(t.res_cap > GM_HAZARD_INLINE_RES_CAP);
    gm_hazard_access_t ind_first = make_indirect_buf(20000);
    gm_hazard_dispatch_t d_first = { .accesses = &ind_first, .count = 1, .indirect = true };
    assert(gm_hazard_needs_barrier(&t, &d_first));

    gm_hazard_destroy(&t);
}

static void test_indirect_memory_and_heap_aliasing(void) {
    gm_hazard_tracker_t t;
    gm_hazard_init(&t, true);

    const uint64_t shared_mem = UINT64_C(0xD00D0000);
    const uint64_t tracked_heap = UINT64_C(0xFEED0001);
    const uint64_t untracked_heap = UINT64_C(0xFEED0002);

    /* 1. VkDeviceMemory sub-allocation range aliasing survives direct barrier. */
    gm_hazard_access_t w_mem = make_buf(1101, true);
    w_mem.mem_id = shared_mem;
    w_mem.mem_offset = 0u;
    w_mem.mem_size = 4096u;
    gm_hazard_dispatch_t dw_mem = { .accesses = &w_mem, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &dw_mem));

    gm_hazard_on_barrier(&t, false); /* Direct barrier wipes mem_ranges, keeps indirect_mem_ranges. */
    assert(t.mem_range_count == 0u);
    assert(t.indirect_mem_range_count == 1u);

    gm_hazard_access_t ind_overlap = make_indirect_buf(1102); /* distinct res_id */
    ind_overlap.mem_id = shared_mem;
    ind_overlap.mem_offset = 2048u;
    ind_overlap.mem_size = 12u;
    gm_hazard_dispatch_t d_overlap = { .accesses = &ind_overlap, .count = 1, .indirect = true };
    assert(gm_hazard_needs_barrier(&t, &d_overlap));

    gm_hazard_access_t ind_disjoint = make_indirect_buf(1103);
    ind_disjoint.mem_id = shared_mem;
    ind_disjoint.mem_offset = 4096u;
    ind_disjoint.mem_size = 12u;
    gm_hazard_dispatch_t d_disjoint = { .accesses = &ind_disjoint, .count = 1, .indirect = true };
    assert(!gm_hazard_needs_barrier(&t, &d_disjoint));

    gm_hazard_on_barrier(&t, true);
    assert(t.indirect_mem_range_count == 0u);
    assert(!gm_hazard_needs_barrier(&t, &d_overlap));

    /* 2. MTLHeap placement range aliasing survives direct barrier. */
    gm_hazard_access_t w_hp = make_buf(1201, true);
    w_hp.heap_id = tracked_heap;
    w_hp.heap_mode = GM_HAZARD_TRACKED;
    w_hp.heap_offset = 0u;
    w_hp.heap_size = 4096u;
    gm_hazard_dispatch_t dw_hp = { .accesses = &w_hp, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &dw_hp));

    gm_hazard_on_barrier(&t, false);
    assert(t.heap_range_count == 0u);
    assert(t.indirect_heap_range_count == 1u);

    gm_hazard_access_t ind_hp_ov = make_indirect_buf(1202);
    ind_hp_ov.heap_id = tracked_heap;
    ind_hp_ov.heap_mode = GM_HAZARD_TRACKED;
    ind_hp_ov.heap_offset = 1024u;
    ind_hp_ov.heap_size = 12u;
    gm_hazard_dispatch_t d_hp_ov = { .accesses = &ind_hp_ov, .count = 1, .indirect = true };
    assert(gm_hazard_needs_barrier(&t, &d_hp_ov));

    gm_hazard_access_t ind_hp_dis = make_indirect_buf(1203);
    ind_hp_dis.heap_id = tracked_heap;
    ind_hp_dis.heap_mode = GM_HAZARD_TRACKED;
    ind_hp_dis.heap_offset = 4096u;
    ind_hp_dis.heap_size = 12u;
    gm_hazard_dispatch_t d_hp_dis = { .accesses = &ind_hp_dis, .count = 1, .indirect = true };
    assert(!gm_hazard_needs_barrier(&t, &d_hp_dis));

    /* Aliasable indirect buffer on same tracked heap conflicts with any write on that heap. */
    ind_hp_dis.aliasable = true;
    assert(gm_hazard_needs_barrier(&t, &d_hp_dis));

    /* 3. Aliasable heap write conflicts with non-aliasable disjoint indirect buffer after direct barrier. */
    gm_hazard_on_barrier(&t, true);
    gm_hazard_access_t w_hp_al = make_buf(1204, true);
    w_hp_al.heap_id = tracked_heap;
    w_hp_al.heap_mode = GM_HAZARD_TRACKED;
    w_hp_al.heap_offset = 0u;
    w_hp_al.heap_size = 4096u;
    w_hp_al.aliasable = true;
    gm_hazard_dispatch_t dw_hp_al = { .accesses = &w_hp_al, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &dw_hp_al));
    gm_hazard_on_barrier(&t, false);

    ind_hp_dis.aliasable = false;
    assert(gm_hazard_needs_barrier(&t, &d_hp_dis));

    /* 4. Untracked indirect buffer on untracked heap skips automatic indirect barrier. */
    gm_hazard_on_barrier(&t, true);
    gm_hazard_access_t w_ut = make_buf(1301, true);
    w_ut.heap_id = untracked_heap;
    w_ut.heap_mode = GM_HAZARD_UNTRACKED;
    gm_hazard_dispatch_t dw_ut = { .accesses = &w_ut, .count = 1 };
    assert(!gm_hazard_evaluate_and_record(&t, &dw_ut));
    gm_hazard_access_t ind_ut = make_indirect_buf(1301);
    ind_ut.heap_id = untracked_heap;
    ind_ut.heap_mode = GM_HAZARD_UNTRACKED;
    gm_hazard_dispatch_t d_ut = { .accesses = &ind_ut, .count = 1, .indirect = true };
    assert(!gm_hazard_needs_barrier(&t, &d_ut));

    gm_hazard_destroy(&t);
}

int main(void) {
    test_disjoint_and_rar();
    test_raw_war_waw_and_gen_advance();
    test_suballoc_memory_ranges();
    test_heap_aliasing();
    test_untracked_mode();
    test_wild_bda_fallback();
    test_kill_switch_conservative_mode();
    test_growth_and_o1_clear_and_range_cap();
    test_indirect_hazard_preserved_across_direct_barrier();
    test_indirect_saturation_wild_and_overflow();
    test_indirect_memory_and_heap_aliasing();
    printf("PASS test-core-hazard\n");
    return 0;
}
