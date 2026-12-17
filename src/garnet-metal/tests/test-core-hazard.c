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

    /* Explicit barrier clears gen 4 -> gen 5; read 10 needs 0 barrier */
    gm_hazard_on_barrier(&t);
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
    gm_hazard_on_barrier(&t);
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
    gm_hazard_on_barrier(&t);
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
    gm_hazard_on_barrier(&t);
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
    gm_hazard_on_barrier(&t);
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

int main(void) {
    test_disjoint_and_rar();
    test_raw_war_waw_and_gen_advance();
    test_suballoc_memory_ranges();
    test_heap_aliasing();
    test_untracked_mode();
    test_wild_bda_fallback();
    test_kill_switch_conservative_mode();
    test_growth_and_o1_clear_and_range_cap();
    printf("PASS test-core-hazard\n");
    return 0;
}
