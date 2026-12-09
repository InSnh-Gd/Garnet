// test-heap-alloc.c: regression tests for MTLHeap pf 115 RGBA16Float
// tiled alignment parity, 3-7 MiB mediaanalysisd-shaped multi-texture heaps,
// retired-handle eviction & coalescing, and source pins on garnet_resources.m /
// garnet_device.m.
//
// Host build:
//   clang -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
//     -Isrc/garnet-metal src/garnet-metal/test-heap-alloc.c -o test-heap-alloc

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_heapalloc.h"
#include "garnet_heap_backing.h"

static int fails;
static int checks;

#define CHECK(name, cond, ...) do { \
    checks++; \
    int ok_ = (cond); \
    if (!ok_) { \
        fprintf(stderr, "FAIL %s: ", name); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
        fails++; \
    } \
} while (0)

#define KIB (UINT64_C(1) << 10)
#define MIB (UINT64_C(1) << 20)

static char *read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        char alt[512];
        snprintf(alt, sizeof(alt), "src/garnet-metal/%s", path);
        f = fopen(alt, "rb");
    }
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

typedef struct {
    int destroyed;
    int handle_open;
} mock_backing;

static int sim_evict_and_collect(rdna4hb_heap *h, uint64_t completed,
                                 uint64_t *freed_blocks_out) {
    int evicted = 0;
    rdna4hb_reap(h, completed);
    for (;;) {
        uint64_t lid = 0, bid = 0;
        void *owner = NULL;
        if (!rdna4hb_finalize_candidate(h, &lid, &bid, &owner)) break;
        mock_backing *mb = (mock_backing *)owner;
        mb->destroyed++;
        if (mb->handle_open) {
            mb->handle_open = 0;
            rdna4hb_handle_close(h, bid);
        }
        rdna4hb_finalized(h, lid);
        evicted++;
    }
    for (;;) {
        uint64_t lid = 0, bid = 0;
        void *owner = NULL;
        if (!rdna4hb_evict_candidate(h, &lid, &bid, &owner)) break;
        mock_backing *mb = (mock_backing *)owner;
        mb->destroyed++;
        if (mb->handle_open) {
            mb->handle_open = 0;
            rdna4hb_handle_close(h, bid);
        }
        rdna4hb_finalized_retired(h, lid);
        evicted++;
    }
    rdna4hb_reclaim gone;
    while (rdna4hb_take_reclaimable(h, &gone)) {
        if (freed_blocks_out) (*freed_blocks_out)++;
    }
    return evicted;
}

static int sim_alloc_with_owner(RDNA4HeapAlloc *ha, rdna4hb_heap *hb,
                                uint64_t mr_size, uint64_t mr_align,
                                uint64_t gran, uint32_t mem_bits,
                                int dedicated, int requires_dedicated,
                                uint64_t completed, mock_backing *owner,
                                uint64_t *logical_id_out, uint64_t *lease_out,
                                uint64_t *block_out, uint64_t *freed_blocks_out,
                                uint64_t *alloc_blocks_out) {
    uint64_t g = gran ? gran : 1;
    uint64_t ext = rdna4ha_alup(mr_size, g);
    uint64_t al = mr_align > g ? mr_align : g;
    uint64_t loff = 0, lid = 0;
    if (!rdna4ha_alloc_ext(ha, mr_size, ext, al, &loff, &lid)) return 0;

    int try_dedicated = dedicated;
    for (int pass = 0; pass < 2; pass++) {
        rdna4hb_reap(hb, completed);
        for (int attempt = 0; attempt < 5; attempt++) {
            rdna4hb_res res = {0};
            int act = rdna4hb_alloc(hb, mr_size, mr_align, g, mem_bits,
                                    0, 0, try_dedicated, NULL, &res);
            if (act == RDNA4HB_R_OK) {
                if (!rdna4hb_handle_open(hb, res.block)) {
                    rdna4ha_free(ha, lid);
                    return 0;
                }
                owner->handle_open = 1;
                if (!rdna4hb_lease_owner(hb, res.lease, owner)) {
                    rdna4hb_handle_close(hb, res.block);
                    owner->handle_open = 0;
                    rdna4ha_free(ha, lid);
                    return 0;
                }
                if (logical_id_out) *logical_id_out = lid;
                if (lease_out) *lease_out = res.lease;
                if (block_out) *block_out = res.block;
                return 1;
            }
            if (act == RDNA4HB_R_RETRY) {
                sim_evict_and_collect(hb, completed, freed_blocks_out);
                continue;
            }
            if (act == RDNA4HB_R_NEED_BLOCK) {
                uint64_t bid = 0;
                uint32_t mtype = 0;
                while (mtype < 32 && !(mem_bits & (1u << mtype))) mtype++;
                uintptr_t tok = (uintptr_t)(0x10000 + (hb->block_ctr + 1) * 0x100);
                if (!rdna4hb_add_block(hb, res.block_size, mtype, 0,
                                       try_dedicated, res.exclusive, 0,
                                       (void *)tok, NULL, &bid))
                    break;
                if (alloc_blocks_out) (*alloc_blocks_out)++;
                continue;
            }
            break;
        }
        if (try_dedicated && !requires_dedicated) {
            try_dedicated = 0;
            continue;
        }
        break;
    }
    rdna4ha_free(ha, lid);
    return 0;
}

static void test_pf115_query_extent_and_alignment_parity(void) {
    uint64_t sz = 0, al = 0;

    // RADV real-world pf 115 (RGBA16Float) 299x299 tiled image:
    // bufferImageGranularity = 1, mr.size = 778240 (11.875 * 64 KiB), mr.align = 65536.
    // Query size must round up to 786432 (12 * 64 KiB) so multi-texture heap packing
    // never runs out of room from inter-texture alignment gaps.
    CHECK("pf 115 299x299 RADV gran=1 rounds query size to 64 KiB alignment",
          rdna4ha_query_extent(778240ULL, 65536ULL, 1ULL, 0, 0, &sz, &al) &&
              sz == 786432ULL && al == 65536ULL && (sz % al) == 0,
          "got size=%llu align=%llu", (unsigned long long)sz, (unsigned long long)al);

    // Pack 4 and 8 pf 115 textures into heaps sized from heapTextureSizeAndAlignWithDescriptor:.
    // Before rounding query size up to align, 4 * 778240 = 3112960 failed on texture #4
    // (needed 3 * 786432 + 778240 = 3137536).
    for (int count = 4; count <= 8; count += 4) {
        RDNA4HeapAlloc ha;
        rdna4ha_init(&ha, (uint64_t)count * sz);
        int all_fit = 1;
        for (int i = 0; i < count; i++) {
            uint64_t off = 0, id = 0;
            if (!rdna4ha_alloc_ext(&ha, 778240ULL, 778240ULL, 65536ULL, &off, &id) ||
                (off % 65536ULL) != 0) {
                all_fit = 0;
                break;
            }
        }
        CHECK("pf 115 multi-texture heap sized from query fits all textures",
              all_fit && ha.used == (uint64_t)count * 778240ULL,
              "count=%d all_fit=%d used=%llu/%llu",
              count, all_fit, (unsigned long long)ha.used, (unsigned long long)ha.size);
        rdna4ha_destroy(&ha);
    }

    // Granularity > mr.align (test-heap-execution.m parity).
    CHECK("gran=64 KiB dominates align=16 KiB",
          rdna4ha_query_extent(131073ULL, 16384ULL, 65536ULL, 0, 0, &sz, &al) &&
              sz == 196608ULL && al == 65536ULL,
          "got size=%llu align=%llu", (unsigned long long)sz, (unsigned long long)al);

    // Large host-import buffer (>64 MiB Shared/Managed).
    CHECK("host import aligns extent and alignment to hostAlign=256 KiB",
          rdna4ha_query_extent((64 * MIB) + 1, 4096ULL, 65536ULL, 1, 256 * KIB, &sz, &al) &&
              sz == (64 * MIB) + (256 * KIB) && al == 256 * KIB,
          "got size=%llu align=%llu", (unsigned long long)sz, (unsigned long long)al);

    // Invalid inputs and overflow must fail closed.
    CHECK("invalid and overflowing query extents refuse",
          !rdna4ha_query_extent(0, 4096, 1, 0, 0, &sz, &al) &&
              !rdna4ha_query_extent(4096, 0, 1, 0, 0, &sz, &al) &&
              !rdna4ha_query_extent(4096, 3, 1, 0, 0, &sz, &al) &&
              !rdna4ha_query_extent(4096, 4096, 3, 0, 0, &sz, &al) &&
              !rdna4ha_query_extent(4096, 4096, 1, 1, 0, &sz, &al) &&
              !rdna4ha_query_extent(UINT64_MAX - 10, 65536, 1, 0, 0, &sz, &al),
          "invalid cases rejected");
}

static void test_mediaanalysisd_shattered_2mib_and_3_to_7mib_heaps(void) {
    // 1. Exact replay of mediaanalysisd 2 MiB heap: small buffers total 589,824 B,
    //    become aliasable & GPU-retired while ObjC wrappers stay alive (handles > 0),
    //    then a 1,966,080 B request arrives. Must evict retired blocks and succeed.
    {
        RDNA4HeapAlloc ha;
        rdna4hb_heap hb;
        rdna4ha_init(&ha, 2 * MIB);
        rdna4hb_init(&hb, 2 * MIB, RDNA4HB_MAX_NORMAL);

        const uint64_t wave1[] = { 131072, 131072, 131072, 131072, 65536 }; // 589,824 B
        mock_backing owners1[5] = {{0}};
        uint64_t lids[5] = {0}, leases[5] = {0};
        uint64_t freed = 0, allocs = 0;

        int w1_ok = 1;
        for (int i = 0; i < 5; i++) {
            w1_ok &= sim_alloc_with_owner(&ha, &hb, wave1[i], 256, 1, 1, 0, 0, 10,
                                          &owners1[i], &lids[i], &leases[i], NULL,
                                          &freed, &allocs);
        }
        CHECK("2 MiB wave1 allocates 589,824 B across exact blocks",
              w1_ok && hb.backing == 589824ULL,
              "ok=%d backing=%llu", w1_ok, (unsigned long long)hb.backing);

        // makeAliasable while ObjC objects remain alive; GPU serial 10 already complete.
        for (int i = 0; i < 5; i++) {
            rdna4ha_free(&ha, lids[i]);
            rdna4hb_release(&hb, leases[i], 10);
        }
        rdna4hb_reap(&hb, 10);
        CHECK("2 MiB retired blocks report full 2 MiB maxAvailable",
              rdna4hb_max_available(&hb, 256, 1, 0) == 2 * MIB &&
                  rdna4hb_has_evictable_retired(&hb) == 1,
              "maxAvail=%llu evictable=%d",
              (unsigned long long)rdna4hb_max_available(&hb, 256, 1, 0),
              rdna4hb_has_evictable_retired(&hb));

        // Now request 1,966,080 B — previously failed with "backing 589824 of 2097152".
        mock_backing big_owner = {0};
        uint64_t big_lid = 0, big_lease = 0;
        int big_ok = sim_alloc_with_owner(&ha, &hb, 1966080ULL, 256, 1, 1, 0, 0, 10,
                                          &big_owner, &big_lid, &big_lease, NULL,
                                          &freed, &allocs);
        int all_destroyed = 1;
        for (int i = 0; i < 5; i++) all_destroyed &= (owners1[i].destroyed == 1 && !owners1[i].handle_open);
        CHECK("2 MiB 1,966,080 B allocation evicts retired blocks and succeeds",
              big_ok && freed == 5 && all_destroyed && hb.backing == 1966080ULL && hb.backing <= hb.size,
              "ok=%d freed=%llu all_destroyed=%d backing=%llu/%llu",
              big_ok, (unsigned long long)freed, all_destroyed,
              (unsigned long long)hb.backing, (unsigned long long)hb.size);

        rdna4ha_free(&ha, big_lid);
        rdna4hb_release(&hb, big_lease, 11);
        sim_evict_and_collect(&hb, 11, &freed);
        CHECK("2 MiB cleanup reclaims everything", hb.backing == 0 && hb.nlease == 0 && hb.nblk == 0,
              "backing=%llu nlease=%zu nblk=%zu", (unsigned long long)hb.backing, hb.nlease, hb.nblk);
        rdna4ha_destroy(&ha);
        rdna4hb_destroy(&hb);
    }

    // 2. mediaanalysisd 3.28 MiB (3,440,640 B), 6.15 MiB (6,447,104 B), and
    //    6.75 MiB (7,077,888 B) pf 115 multi-texture heaps across 3 aliasing waves.
    const uint64_t heap_sizes[3] = { 3440640ULL, 6447104ULL, 7077888ULL };
    for (int hi = 0; hi < 3; hi++) {
        uint64_t hsz = heap_sizes[hi];
        RDNA4HeapAlloc ha;
        rdna4hb_heap hb;
        rdna4ha_init(&ha, hsz);
        rdna4hb_init(&hb, hsz, RDNA4HB_MAX_NORMAL);

        // Batch 1: many small pf 115 textures filling nearly the entire 3-7 MiB heap.
        const uint64_t small_sizes[] = {
            46080, 98304, 196608, 245760, 262144, 393216, 442368, 552960, 573440, 622592
        };
        mock_backing w1_owners[32] = {{0}};
        uint64_t w1_lids[32] = {0}, w1_leases[32] = {0};
        int w1_n = 0;
        uint64_t freed = 0, allocs = 0;
        for (int pass = 0; pass < 2 && w1_n < 32; pass++) {
            for (int i = 0; i < 10 && w1_n < 32; i++) {
                uint64_t req = small_sizes[i];
                if (ha.used + req > hsz) continue;
                int ok = sim_alloc_with_owner(&ha, &hb, req, 4096, 1, 1, 0, 0, 1,
                                              &w1_owners[w1_n], &w1_lids[w1_n], &w1_leases[w1_n],
                                              NULL, &freed, &allocs);
                if (ok) w1_n++;
            }
        }
        CHECK("mediaanalysisd 3-7 MiB wave1 populates heap", w1_n >= 5 && hb.backing <= hsz,
              "hsz=%llu w1_n=%d backing=%llu", (unsigned long long)hsz, w1_n, (unsigned long long)hb.backing);

        // Mark all wave1 textures aliasable and complete serial 1 (objects still alive).
        for (int i = 0; i < w1_n; i++) {
            rdna4ha_free(&ha, w1_lids[i]);
            rdna4hb_release(&hb, w1_leases[i], 1);
        }
        rdna4hb_reap(&hb, 1);

        // Batch 2: large pf 115 textures (2,064,384 B + 1,130,496 B + 16,128 B = 3,211,008 B <= 3.28 MiB).
        const uint64_t wave2[] = { 2064384ULL, 1130496ULL, 16128ULL };
        mock_backing w2_owners[3] = {{0}};
        uint64_t w2_lids[3] = {0}, w2_leases[3] = {0};
        int w2_ok = 1;
        for (int i = 0; i < 3; i++) {
            w2_ok &= sim_alloc_with_owner(&ha, &hb, wave2[i], 65536, 1, 1, 0, 0, 1,
                                          &w2_owners[i], &w2_lids[i], &w2_leases[i],
                                          NULL, &freed, &allocs);
        }
        CHECK("mediaanalysisd 3-7 MiB wave2 large pf 115 textures succeed without NIL",
              w2_ok && hb.backing <= hsz && freed > 0,
              "hsz=%llu w2_ok=%d backing=%llu freed=%llu",
              (unsigned long long)hsz, w2_ok, (unsigned long long)hb.backing, (unsigned long long)freed);

        // Batch 3: keep w2[0] (2,064,384 B) LIVE while retiring w2[1] + w2[2],
        // then allocate a new 737,280 B + 393,216 B pair (total 1,130,496 B).
        rdna4ha_free(&ha, w2_lids[1]);
        rdna4hb_release(&hb, w2_leases[1], 2);
        rdna4ha_free(&ha, w2_lids[2]);
        rdna4hb_release(&hb, w2_leases[2], 2);
        rdna4hb_reap(&hb, 2);

        mock_backing w3_owners[2] = {{0}};
        uint64_t w3_lids[2] = {0}, w3_leases[2] = {0};
        int w3_ok = sim_alloc_with_owner(&ha, &hb, 737280ULL, 65536, 1, 1, 0, 0, 2,
                                         &w3_owners[0], &w3_lids[0], &w3_leases[0],
                                         NULL, &freed, &allocs) &&
                    sim_alloc_with_owner(&ha, &hb, 393216ULL, 65536, 1, 1, 0, 0, 2,
                                         &w3_owners[1], &w3_lids[1], &w3_leases[1],
                                         NULL, &freed, &allocs);
        CHECK("mediaanalysisd 3-7 MiB wave3 partial live + retired reuse succeeds",
              w3_ok && w2_owners[0].destroyed == 0 && hb.backing <= hsz,
              "hsz=%llu w3_ok=%d live_intact=%d backing=%llu",
              (unsigned long long)hsz, w3_ok, w2_owners[0].destroyed == 0, (unsigned long long)hb.backing);

        rdna4ha_free(&ha, w2_lids[0]); rdna4hb_release(&hb, w2_leases[0], 3);
        rdna4ha_free(&ha, w3_lids[0]); rdna4hb_release(&hb, w3_leases[0], 3);
        rdna4ha_free(&ha, w3_lids[1]); rdna4hb_release(&hb, w3_leases[1], 3);
        sim_evict_and_collect(&hb, 3, &freed);
        CHECK("mediaanalysisd 3-7 MiB full drain clean", hb.backing == 0 && hb.nlease == 0,
              "hsz=%llu backing=%llu nlease=%zu", (unsigned long long)hsz, (unsigned long long)hb.backing, hb.nlease);
        rdna4ha_destroy(&ha);
        rdna4hb_destroy(&hb);
    }
}

static void test_inflight_safety_and_same_block_reuse_and_dedicated_fallback(void) {
    // 1. In-flight retired leases (stamp > completed) MUST NOT be evicted.
    {
        RDNA4HeapAlloc ha;
        rdna4hb_heap hb;
        rdna4ha_init(&ha, 786432ULL);
        rdna4hb_init(&hb, 786432ULL, RDNA4HB_MAX_NORMAL);

        mock_backing o1 = {0}, o2 = {0};
        uint64_t lid1 = 0, lease1 = 0, freed = 0, allocs = 0;
        CHECK("768 KiB initial pf 115 alloc",
              sim_alloc_with_owner(&ha, &hb, 778240ULL, 65536, 1, 1, 0, 0, 5,
                                   &o1, &lid1, &lease1, NULL, &freed, &allocs),
              "backing=%llu", (unsigned long long)hb.backing);
        rdna4ha_free(&ha, lid1);
        rdna4hb_release(&hb, lease1, 6); // serial 6 still in flight (completed=5)
        rdna4hb_reap(&hb, 5);
        CHECK("in-flight block is NOT evictable and refuses reuse",
              !rdna4hb_has_evictable_retired(&hb) &&
                  rdna4hb_max_available(&hb, 65536, 1, 0) < 778240ULL &&
                  !sim_alloc_with_owner(&ha, &hb, 778240ULL, 65536, 1, 1, 0, 0, 5,
                                        &o2, NULL, NULL, NULL, &freed, &allocs) &&
                  o1.destroyed == 0,
              "evictable=%d destroyed=%d", rdna4hb_has_evictable_retired(&hb), o1.destroyed);

        // Once serial 6 completes, reusing the SAME block succeeds WITHOUT freeing it!
        uint64_t b2 = 0, lid2 = 0, lease2 = 0;
        CHECK("completed serial reuses existing block without unnecessary churn",
              sim_alloc_with_owner(&ha, &hb, 778240ULL, 65536, 1, 1, 0, 0, 6,
                                   &o2, &lid2, &lease2, &b2, &freed, &allocs) &&
                  allocs == 1 && freed == 0 && b2 == 1 && o1.destroyed == 0,
              "allocs=%llu freed=%llu b2=%llu", (unsigned long long)allocs,
              (unsigned long long)freed, (unsigned long long)b2);
        rdna4ha_free(&ha, lid2);
        rdna4hb_release(&hb, lease2, 7);
        sim_evict_and_collect(&hb, 7, &freed);
        CHECK("both owners destroyed exactly once on full reclaim",
              o1.destroyed == 1 && o2.destroyed == 1 && hb.backing == 0,
              "o1=%d o2=%d backing=%llu", o1.destroyed, o2.destroyed, (unsigned long long)hb.backing);
        rdna4ha_destroy(&ha);
        rdna4hb_destroy(&hb);
    }

    // 2. prefersDedicated && !requiresDedicated falls back to existing non-dedicated slab
    //    when remaining unbacked capacity is zero but the slab has free space.
    {
        RDNA4HeapAlloc ha;
        rdna4hb_heap hb;
        rdna4ha_init(&ha, 16 * MIB);
        rdna4hb_init(&hb, 16 * MIB, RDNA4HB_MAX_NORMAL);

        mock_backing o_slab = {0}, o_fill[3] = {{0}}, o_pref = {0};
        uint64_t l_slab = 0, s_slab = 0, freed = 0, allocs = 0;
        // First small alloc in 16 MiB heap creates a 4 MiB shared slab (3.75 MiB free inside).
        CHECK("initial small alloc creates 4 MiB slab",
              sim_alloc_with_owner(&ha, &hb, 256 * KIB, 65536, 1, 1, 0, 0, 0,
                                   &o_slab, &l_slab, &s_slab, NULL, &freed, &allocs) &&
                  hb.backing == 4 * MIB,
              "backing=%llu", (unsigned long long)hb.backing);
        // Consume the remaining 12 MiB with 3 dedicated 4 MiB blocks so remaining == 0.
        uint64_t l_fill[3] = {0}, s_fill[3] = {0};
        int fill_ok = 1;
        for (int i = 0; i < 3; i++) {
            fill_ok &= sim_alloc_with_owner(&ha, &hb, 4 * MIB, 65536, 1, 1, 1, 1, 0,
                                            &o_fill[i], &l_fill[i], &s_fill[i], NULL,
                                            &freed, &allocs);
        }
        CHECK("dedicated blocks fill remaining 12 MiB", fill_ok && hb.backing == 16 * MIB,
              "fill_ok=%d backing=%llu", fill_ok, (unsigned long long)hb.backing);

        // Now a 1 MiB image with prefersDedicated=1, requiresDedicated=0 arrives:
        // dedicated fails (remaining==0), fallback to non-dedicated packs into the 4 MiB slab!
        uint64_t l_pref = 0, s_pref = 0, b_pref = 0;
        CHECK("prefersDedicated falls back to non-dedicated slab when remaining==0",
              sim_alloc_with_owner(&ha, &hb, 1 * MIB, 65536, 1, 1, 1, 0, 0,
                                   &o_pref, &l_pref, &s_pref, &b_pref, &freed, &allocs) &&
                  b_pref == 1 && hb.backing == 16 * MIB,
              "b_pref=%llu backing=%llu", (unsigned long long)b_pref, (unsigned long long)hb.backing);

        // Meanwhile a truly requiresDedicated=1 image must still fail cleanly.
        mock_backing o_req = {0};
        CHECK("requiresDedicated=1 still refuses when remaining==0",
              !sim_alloc_with_owner(&ha, &hb, 1 * MIB, 65536, 1, 1, 1, 1, 0,
                                    &o_req, NULL, NULL, NULL, &freed, &allocs),
              "requiresDedicated refused");

        rdna4ha_free(&ha, l_slab); rdna4hb_release(&hb, s_slab, 1);
        rdna4ha_free(&ha, l_pref); rdna4hb_release(&hb, s_pref, 1);
        for (int i = 0; i < 3; i++) {
            rdna4ha_free(&ha, l_fill[i]); rdna4hb_release(&hb, s_fill[i], 1);
        }
        sim_evict_and_collect(&hb, 1, &freed);
        CHECK("dedicated fallback cleanup clean", hb.backing == 0 && hb.nlease == 0,
              "backing=%llu nlease=%zu", (unsigned long long)hb.backing, hb.nlease);
        rdna4ha_destroy(&ha);
        rdna4hb_destroy(&hb);
    }
}

// Reproduces the MPS makeAliasable pattern where retired empty blocks still have
// live non-detached owners (eviction returns 0) and a smaller subsequent request
// arrives: allow_oversized_reuse must reuse the empty retired block with zero new
// backing growth, while a strictly-larger request past softCap must fail cleanly.
static void test_live_retired_oversized_reuse_and_convergence(void) {
    rdna4hb_heap hb;
    rdna4hb_init(&hb, 4 * MIB, RDNA4HB_MAX_NORMAL);

    // Fill a 4 MiB heap with two 1.5 MiB blocks + one 1 MiB block (all < 4 MiB target),
    // then alias/retire them while their owners stay live (handles > 0, cannot evict).
    mock_backing owners[3] = {{0}};
    uint64_t sizes[3] = { 1536 * KIB, 1536 * KIB, 1024 * KIB };
    uint64_t leases[3] = {0};
    uint64_t blocks[3] = {0};
    for (int i = 0; i < 3; i++) {
        rdna4hb_res res = {0};
        int act = rdna4hb_alloc(&hb, sizes[i], 65536, 4096, 1, 0, 0, 0, NULL, &res);
        CHECK("live-retired setup needs exact block", act == RDNA4HB_R_NEED_BLOCK, "act=%d", act);
        uintptr_t tok = (uintptr_t)(0x20000 + (i + 1) * 0x100);
        CHECK("live-retired setup add_block",
              rdna4hb_add_block(&hb, res.block_size, 0, 0, 0, res.exclusive, 0,
                                (void *)tok, NULL, &blocks[i]),
              "add_block %d", i);
        act = rdna4hb_alloc(&hb, sizes[i], 65536, 4096, 1, 0, 0, 0, &owners[i], &res);
        CHECK("live-retired setup alloc ok", act == RDNA4HB_R_OK && res.block == blocks[i],
              "act=%d blk=%llu", act, (unsigned long long)res.block);
        CHECK("live-retired setup handle_open", rdna4hb_handle_open(&hb, res.block), "handle_open");
        owners[i].handle_open = 1;
        leases[i] = res.lease;
        rdna4hb_release(&hb, leases[i], 1);
    }
    rdna4hb_reap(&hb, 1);
    CHECK("live-retired setup filled 4 MiB heap with 3 empty retired blocks",
          hb.backing == 4 * MIB && hb.nblk == 3 && rdna4hb_has_evictable_retired(&hb),
          "backing=%llu nblk=%zu", (unsigned long long)hb.backing, hb.nblk);

    // Default pass (allow_oversized_reuse=0) skips oversized empty retired blocks (>25% slack)
    // and requests RETRY so detached blocks would be evicted first.
    rdna4hb_res res = {0};
    int act0 = rdna4hb_alloc_ex(&hb, 512 * KIB, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res);
    CHECK("default alloc requests retry before reusing oversized retired block",
          act0 == RDNA4HB_R_RETRY, "act0=%d", act0);

    // When eviction finds only live non-detached owners, retrying with allow_oversized_reuse=1
    // immediately reuses an existing empty retired block with 0 new backing and 0 size growth.
    int act1 = rdna4hb_alloc_ex(&hb, 512 * KIB, 65536, 4096, 1, 0, 0, 0, 1, NULL, &res);
    CHECK("allow_oversized_reuse reuses empty retired block without growing heap",
          act1 == RDNA4HB_R_OK && res.block == blocks[0] && res.offset == 0 &&
              hb.backing == 4 * MIB && hb.size == 4 * MIB && hb.nblk == 3,
          "act1=%d blk=%llu backing=%llu size=%llu nblk=%zu",
          act1, (unsigned long long)res.block, (unsigned long long)hb.backing,
          (unsigned long long)hb.size, hb.nblk);
    rdna4hb_release(&hb, res.lease, 2);
    rdna4hb_reap(&hb, 2);

    // If a request is strictly larger than every live empty retired block (2 MiB > 1.5 MiB),
    // allow_oversized_reuse=1 still returns RETRY so the caller can attempt bounded softCap
    // growth once and fail closed immediately if softCap cannot grow.
    int act2 = rdna4hb_alloc_ex(&hb, 2 * MIB, 65536, 4096, 1, 0, 0, 0, 1, NULL, &res);
    CHECK("larger-than-all-retired-blocks still requests retry for bounded growth or clean fail",
          act2 == RDNA4HB_R_RETRY, "act2=%d", act2);

    // Clean up retired leases/handles.
    sim_evict_and_collect(&hb, 2, NULL);
    CHECK("live-retired cleanup reclaimed all backing", hb.backing == 0 && hb.nlease == 0,
          "backing=%llu nlease=%zu", (unsigned long long)hb.backing, hb.nlease);
    rdna4hb_destroy(&hb);
}

static void test_inflight_aliasable_min_pending_stamp(void) {
    rdna4hb_heap hb;
    const uint64_t heapSz = 38 * MIB;
    const uint64_t texSz = 37 * MIB;
    rdna4hb_init(&hb, heapSz, RDNA4HB_MAX_NORMAL);
    rdna4hb_res res = {0};
    int act = rdna4hb_alloc_ex(&hb, texSz, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res);
    CHECK("first large heap alloc needs block", act == RDNA4HB_R_NEED_BLOCK, "act=%d", act);
    uint64_t blk = 0;
    CHECK("add first block", rdna4hb_add_block(&hb, res.block_size, 0, 0, 0, 0, 0, (void *)0x101, NULL, &blk), "add failed");
    act = rdna4hb_alloc_ex(&hb, texSz, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res);
    CHECK("first large alloc placed", act == RDNA4HB_R_OK, "act=%d", act);
    rdna4hb_release(&hb, res.lease, 7);
    // Serial 7 still in flight -> NO_SPACE, and min_pending_stamp exposes serial 7 for wait/growth.
    act = rdna4hb_alloc_ex(&hb, texSz, 65536, 4096, 1, 0, 0, 0, 1, NULL, &res);
    CHECK("in-flight aliasable lease returns NO_SPACE and exposes oldest stamp",
          act == RDNA4HB_R_NO_SPACE && rdna4hb_min_pending_stamp(&hb) == 7,
          "act=%d stamp=%llu", act, (unsigned long long)rdna4hb_min_pending_stamp(&hb));
    rdna4hb_reap(&hb, 7);
    CHECK("reaped lease clears pending stamp and reuses block",
          rdna4hb_min_pending_stamp(&hb) == 0 &&
              rdna4hb_alloc_ex(&hb, texSz, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_OK,
          "stamp=%llu", (unsigned long long)rdna4hb_min_pending_stamp(&hb));
    rdna4hb_destroy(&hb);
}

static void test_mixed_heap_usage_and_inflight_recovery_policy(void) {
    // Mixed automatic heap layout (compact 1008 + buffer 65552 + BGRA8 1024 + RGBA16F 512):
    // every logical release drops usedSize immediately while physical leases stay fence-gated.
    RDNA4HeapAlloc ha;
    rdna4ha_init(&ha, 1130496u);
    uint64_t off[4] = {0}, ids[4] = {0};
    const uint64_t sz[4] = { 1008u, 65552u, 1024u, 512u };
    const uint64_t al[4] = { 16u, 16u, 256u, 256u };
    for (int i = 0; i < 4; i++) {
        CHECK("mixed logical alloc succeeds",
              rdna4ha_alloc_ext(&ha, sz[i], sz[i], al[i], &off[i], &ids[i]),
              "i=%d sz=%llu", i, (unsigned long long)sz[i]);
    }
    CHECK("mixed logical usedSize sums all four resources", ha.used == 68096u,
          "used=%llu", (unsigned long long)ha.used);
    rdna4ha_free(&ha, ids[0]);
    CHECK("releasing compact drops usedSize immediately", ha.used == 67088u,
          "used=%llu", (unsigned long long)ha.used);
    rdna4ha_free(&ha, ids[1]);
    rdna4ha_free(&ha, ids[2]);
    rdna4ha_free(&ha, ids[3]);
    CHECK("releasing all mixed resources zeros usedSize", ha.used == 0u && ha.nblk == 0u,
          "used=%llu nblk=%zu", (unsigned long long)ha.used, ha.nblk);
    rdna4ha_destroy(&ha);

    // Space-recovery policy: untracked heaps refuse in-flight aliasing (NO_SPACE)
    // without growing backing or blocking; tracked heaps pipeline up to softCap,
    // and completed retired-handle blocks (RETRY) recover on both hazard modes.
    CHECK("untracked heap refuses NO_SPACE in-flight recovery",
          rdna4hb_should_recover_space(RDNA4HB_R_NO_SPACE, 0) == 0,
          "expected 0");
    CHECK("tracked heap enables NO_SPACE in-flight recovery",
          rdna4hb_should_recover_space(RDNA4HB_R_NO_SPACE, 1) == 1,
          "expected 1");
    CHECK("RETRY retired-handle recovery enabled regardless of hazard mode",
          rdna4hb_should_recover_space(RDNA4HB_R_RETRY, 0) == 1 &&
              rdna4hb_should_recover_space(RDNA4HB_R_RETRY, 1) == 1,
          "expected 1 for both");
    CHECK("non-recovery actions stay gated off",
          rdna4hb_should_recover_space(RDNA4HB_R_OK, 1) == 0 &&
              rdna4hb_should_recover_space(RDNA4HB_R_NEED_BLOCK, 1) == 0 &&
              rdna4hb_should_recover_space(RDNA4HB_R_INVALID, 1) == 0,
          "expected 0");

    // Soft-cap computation: NO_SPACE applies 64 MiB floor (bounded by budget); RETRY stays at 4x.
    CHECK("NO_SPACE small tracked heap gets 64 MiB soft-cap floor",
          rdna4hb_recovery_soft_cap(4 * MIB, 512 * MIB, RDNA4HB_R_NO_SPACE) == 64 * MIB,
          "got=%llu", (unsigned long long)rdna4hb_recovery_soft_cap(4 * MIB, 512 * MIB, RDNA4HB_R_NO_SPACE));
    CHECK("NO_SPACE 38 MiB tracked heap scales to 4x within budget",
          rdna4hb_recovery_soft_cap(38 * MIB, 512 * MIB, RDNA4HB_R_NO_SPACE) == 152 * MIB,
          "got=%llu", (unsigned long long)rdna4hb_recovery_soft_cap(38 * MIB, 512 * MIB, RDNA4HB_R_NO_SPACE));
    CHECK("NO_SPACE soft-cap clamps to device allocation budget",
          rdna4hb_recovery_soft_cap(38 * MIB, 100 * MIB, RDNA4HB_R_NO_SPACE) == 100 * MIB,
          "got=%llu", (unsigned long long)rdna4hb_recovery_soft_cap(38 * MIB, 100 * MIB, RDNA4HB_R_NO_SPACE));
    CHECK("RETRY small heap caps at 4x without 64 MiB bump",
          rdna4hb_recovery_soft_cap(4 * MIB, 512 * MIB, RDNA4HB_R_RETRY) == 16 * MIB,
          "got=%llu", (unsigned long long)rdna4hb_recovery_soft_cap(4 * MIB, 512 * MIB, RDNA4HB_R_RETRY));
    CHECK("soft-cap avoids uint64 overflow on huge heap_size",
          rdna4hb_recovery_soft_cap(UINT64_MAX, 0, RDNA4HB_R_NO_SPACE) == UINT64_MAX,
          "got=%llu", (unsigned long long)rdna4hb_recovery_soft_cap(UINT64_MAX, 0, RDNA4HB_R_NO_SPACE));
}

static void test_source_pins(void) {
    char *tex = read_text_file("garnet_textures.m");
    char *heaps = read_text_file("garnet_heaps.m");
    char *dev = read_text_file("garnet_device.m");
    char *comp = read_text_file("garnet_compute_pipelines.m");
    char *shd = read_text_file("garnet_shaders.m");
    char *spv = read_text_file("garnet_spvcache.m");
    CHECK("garnet_textures.m, garnet_heaps.m, and garnet_device.m readable", tex != NULL && heaps != NULL && dev != NULL,
          "run from src/garnet-metal");
    if (tex && heaps && dev) {
        CHECK("garnet_device.m delegates query extent to rdna4ha_query_extent",
              strstr(dev, "rdna4ha_query_extent(mr.size, mr.alignment, RDNA4R.lim.bufferImageGranularity,") != NULL,
              "rdna4ha_query_extent call missing in garnet_device.m");
        CHECK("garnet_device.m queries vkGetImageMemoryRequirements2 via rdna4_heap_image_plan_make",
              strstr(dev, "rdna4_heap_image_plan_make(d, YES, &plan, &error)") != NULL &&
                  strstr(dev, "vkCreateImage(RDNA4R.dev, &plan.create, NULL, &image)") != NULL &&
                  strstr(dev, "rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, NULL, YES)") != NULL,
              "image size/align parity missing in garnet_device.m");
        CHECK("garnet_textures.m shares rdna4_heap_image_plan_make in RDNA4Texture",
              strstr(tex, "rdna4_heap_image_plan_make(d, heap != nil, &plan, err)") != NULL,
              "rdna4_heap_image_plan_make missing in garnet_textures.m");
        CHECK("garnet_heaps.m wires retired-block eviction and one-shot handle close",
              strstr(heaps, "rdna4EvictRetiredBlocksLocked") != NULL &&
                  strstr(heaps, "rdna4hb_evict_candidate") != NULL &&
                  strstr(heaps, "rdna4hb_finalized_retired") != NULL &&
                  strstr(heaps, "rdna4ConsumeHandleOpen") != NULL,
              "eviction helpers missing in garnet_heaps.m");
        CHECK("garnet_heaps.m drains weak-table autoreleases outside _membersMu",
              strstr(heaps, "- (void)rdna4TrackResource:(id)resource") != NULL &&
                  strstr(heaps, "@autoreleasepool {\n        {\n            GM_FAST_MUTEX_GUARD(_gm_heap_lock, &_membersMu);\n            [_members addObject:resource];") != NULL &&
                  strstr(heaps, "@autoreleasepool {\n        {\n            GM_FAST_MUTEX_GUARD(_gm_heap_lock, &_membersMu);\n            snapshot = _members.allObjects;") != NULL,
              "weak NSHashTable autorelease drain missing in garnet_heaps.m");
        CHECK("garnet_heaps.m gates NO_SPACE pipelining on MTLHazardTrackingModeTracked",
              strstr(heaps, "rdna4hb_should_recover_space(action, _hz == (unsigned)MTLHazardTrackingModeTracked ? 1 : 0)") != NULL &&
                  strstr(heaps, "rdna4hb_recovery_soft_cap((uint64_t)_size, caps.allocation_budget, action)") != NULL,
              "tracked-only NO_SPACE recovery gate missing in garnet_heaps.m");
        CHECK("garnet_textures.m falls back from prefersDedicated when !requiresDedicated",
              strstr(tex, "if (!acquired && dedicated && !requiresDedicated)") != NULL,
              "prefersDedicated fallback missing in garnet_textures.m");
    }
    if (comp && shd && spv) {
        CHECK("garnet_compute_pipelines.m parses WMMA pipelines via shared rdna4x_v4_bind_plan_parse",
              strstr(comp, "rdna4x_v4_bind_plan_parse(") != NULL &&
                  strstr(comp, "WMMA tensor matrix binding missing from ABI v4 bind_plan") != NULL &&
                  strstr(comp, "WMMA tensor matrix metadata missing storage buffer bindings") != NULL,
              "WMMA ABI v4 bind_plan validation missing in garnet_compute_pipelines.m");
        CHECK("garnet_shaders.m and garnet_spvcache.m guard standalone unused helpers",
              strstr(shd, "__attribute__((unused)) GARNET_INTERNAL NSString *rdna4x_cached_refusal(") != NULL &&
                  strstr(spv, "__attribute__((unused)) GARNET_INTERNAL VkFormat rdna4_vkvfmt(") != NULL,
              "__attribute__((unused)) missing on rdna4x_cached_refusal or rdna4_vkvfmt");
    }
    free(tex);
    free(heaps);
    free(dev);
    free(comp);
    free(shd);
    free(spv);
}

static void test_warm_slab_retention_and_linear_eviction(void) {
    rdna4hb_heap hb;
    rdna4hb_init(&hb, 16 * MIB, RDNA4HB_MAX_NORMAL);

    // 1. Non-dedicated 4 MiB slab stays cached when keep_slabs=1 and is reclaimed when keep_slabs=0.
    rdna4hb_res res = {0};
    CHECK("warm slab alloc needs 4 MiB block",
          rdna4hb_alloc_ex(&hb, 256 * KIB, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_NEED_BLOCK &&
              res.block_size == 4 * MIB,
          "block_size=%llu", (unsigned long long)res.block_size);
    uint64_t slabId = 0;
    CHECK("warm slab add block",
          rdna4hb_add_block(&hb, res.block_size, 0, 0, 0, 0, 0, (void *)0x501, NULL, &slabId),
          "add_block");
    CHECK("warm slab first suballoc ok",
          rdna4hb_alloc_ex(&hb, 256 * KIB, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_OK &&
              res.block == slabId,
          "blk=%llu", (unsigned long long)res.block);
    rdna4hb_release(&hb, res.lease, 1);
    CHECK("warm slab reap returns newly retired count", rdna4hb_reap(&hb, 1) == 1, "reap");
    rdna4hb_reclaim rec = {0};
    CHECK("keep_slabs=1 retains warm empty non-dedicated slab",
          !rdna4hb_take_reclaimable_ex(&hb, 1, &rec) && hb.nblk == 1 && hb.backing == 4 * MIB,
          "nblk=%zu backing=%llu", hb.nblk, (unsigned long long)hb.backing);
    CHECK("next alloc reuses retained warm slab with zero new Vulkan allocation",
          rdna4hb_alloc_ex(&hb, 512 * KIB, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_OK &&
              res.block == slabId && res.offset == 0 && hb.nblk == 1,
          "blk=%llu off=%llu", (unsigned long long)res.block, (unsigned long long)res.offset);
    rdna4hb_release(&hb, res.lease, 2);
    CHECK("reap second lease", rdna4hb_reap(&hb, 2) == 1, "reap2");
    CHECK("keep_slabs=0 reclaims empty slab under pressure",
          rdna4hb_take_reclaimable_ex(&hb, 0, &rec) && rec.id == slabId && hb.nblk == 0 && hb.backing == 0,
          "nblk=%zu backing=%llu", hb.nblk, (unsigned long long)hb.backing);

    // 2. Dedicated empty block is reclaimed even when keep_slabs=1.
    CHECK("dedicated alloc needs block",
          rdna4hb_alloc_ex(&hb, 1 * MIB, 65536, 4096, 1, 0, 0, 1, 0, NULL, &res) == RDNA4HB_R_NEED_BLOCK,
          "ded");
    uint64_t dedId = 0;
    CHECK("dedicated add block",
          rdna4hb_add_block(&hb, res.block_size, 0, 0, 1, 0, 0, (void *)0x502, NULL, &dedId),
          "ded add");
    CHECK("dedicated lease ok",
          rdna4hb_alloc_ex(&hb, 1 * MIB, 65536, 4096, 1, 0, 0, 1, 0, (void *)0x901, &res) == RDNA4HB_R_OK,
          "ded lease");
    CHECK("dedicated handle open", rdna4hb_handle_open(&hb, dedId), "ded open");
    rdna4hb_release(&hb, res.lease, 3);
    CHECK("dedicated reap", rdna4hb_reap(&hb, 3) == 1, "ded reap");
    uint64_t fl = 0, fb = 0; void *fo = NULL;
    CHECK("dedicated finalize candidate", rdna4hb_finalize_candidate(&hb, &fl, &fb, &fo) && fo == (void *)0x901, "fin");
    rdna4hb_handle_close(&hb, fb);
    rdna4hb_finalized(&hb, fl);
    CHECK("keep_slabs=1 still reclaims empty dedicated block",
          rdna4hb_take_reclaimable_ex(&hb, 1, &rec) && rec.id == dedId && hb.nblk == 0 && hb.backing == 0,
          "ded reclaim");

    // 3. Linear cursor eviction visits mixed live/detached retired leases in one O(N) pass
    //    and maintains per-block lease_count / retired_owners accurately.
    uint64_t blkA = 0, blkB = 0;
    CHECK("cursor add 2 blocks",
          rdna4hb_add_block(&hb, 2 * MIB, 0, 0, 0, 0, 0, (void *)0x601, NULL, &blkA) &&
              rdna4hb_add_block(&hb, 2 * MIB, 0, 0, 0, 0, 0, (void *)0x602, NULL, &blkB),
          "cursor blocks");
    mock_backing liveOwner = { .handle_open = 1 }, detOwner = { .handle_open = 1 };
    uint64_t lA = 0, lB = 0;
    CHECK("cursor alloc on A and B",
          rdna4hb_alloc_ex(&hb, 1 * MIB, 65536, 4096, 1, 0, 0, 0, 0, &liveOwner, &res) == RDNA4HB_R_OK &&
              (lA = res.lease, rdna4hb_handle_open(&hb, res.block)) &&
              rdna4hb_alloc_ex(&hb, 2 * MIB, 65536, 4096, 1, 0, 0, 0, 0, &detOwner, &res) == RDNA4HB_R_OK &&
              (lB = res.lease, rdna4hb_handle_open(&hb, res.block)),
          "cursor allocs");
    rdna4hb_release(&hb, lA, 4);
    rdna4hb_release(&hb, lB, 4);
    CHECK("cursor reap retires both", rdna4hb_reap(&hb, 4) == 2, "cursor reap");
    size_t cursor = 0, seen = 0, evicted = 0;
    for (;;) {
        uint64_t lease = 0, blk = 0; void *own = NULL;
        if (!rdna4hb_evict_candidate_from(&hb, &cursor, &lease, &blk, &own)) break;
        seen++;
        if (own == &liveOwner) continue;
        rdna4hb_handle_close(&hb, blk);
        rdna4hb_finalized_retired(&hb, lease);
        if (cursor > 0) cursor--;
        evicted++;
    }
    for (size_t i = 0; i < hb.nlease; i++) if (hb.lease[i].finalizing) hb.lease[i].finalizing = 0;
    CHECK("cursor pass saw both once and evicted only detached block B",
          seen == 2 && evicted == 1 && rdna4hb_take_reclaimable_ex(&hb, 0, &rec) && rec.id == blkB && hb.nblk == 1,
          "seen=%zu evicted=%zu nblk=%zu", seen, evicted, hb.nblk);
    // 4. Explicit purge (keep_slabs=0) refuses a block while an alias handle is still open,
    //    then reclaims it once the last alias handle closes and its retired lease finalizes.
    CHECK("purge refuses warm slab while alias handle remains open",
          !rdna4hb_take_reclaimable_ex(&hb, 0, &rec) && hb.nblk == 1 && hb.backing == 2 * MIB,
          "nblk=%zu backing=%llu", hb.nblk, (unsigned long long)hb.backing);
    rdna4hb_handle_close(&hb, blkA);
    rdna4hb_finalized_retired(&hb, lA);
    CHECK("keep_slabs=1 retains idle slab after last alias handle closes",
          !rdna4hb_take_reclaimable_ex(&hb, 1, &rec) && hb.nblk == 1 && hb.backing == 2 * MIB &&
              rdna4hb_live_bytes(&hb) == 0,
          "nblk=%zu backing=%llu live=%llu", hb.nblk, (unsigned long long)hb.backing,
          (unsigned long long)rdna4hb_live_bytes(&hb));
    CHECK("explicit purge (keep_slabs=0) reclaims idle slab to zero backing",
          rdna4hb_take_reclaimable_ex(&hb, 0, &rec) && rec.id == blkA && hb.nblk == 0 && hb.backing == 0,
          "nblk=%zu backing=%llu", hb.nblk, (unsigned long long)hb.backing);
    rdna4hb_destroy(&hb);
}

static void test_private_single_slab_and_fast_buffer_query(void) {
    // 1. Face Tracking 38 MiB Private automatic heap: single 2 MiB-aligned slab absorbs
    //    heterogeneous multi-scale tensors (>4 MiB and <4 MiB) with 1 alloc, 0 evictions.
    {
        rdna4hb_heap hb;
        rdna4hb_init(&hb, 38 * MIB, RDNA4HB_MAX_NORMAL);
        rdna4hb_enable_single_slab(&hb);
        rdna4hb_res res = {0};
        CHECK("single-slab 38 MiB first alloc requests single 38 MiB 2 MiB-aligned block",
              rdna4hb_alloc_ex(&hb, 6 * MIB, 256, 1, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_NEED_BLOCK &&
                  res.block_size == 38 * MIB && (res.block_size % RDNA4HB_HUGE_PAGE) == 0,
              "block_size=%llu", (unsigned long long)res.block_size);
        uint64_t blk = 0;
        CHECK("single-slab add 38 MiB block",
              rdna4hb_add_block(&hb, res.block_size, 0, 0, 0, 0, 0, (void *)0x701, NULL, &blk),
              "add_block");
        // Suballocate heterogeneous tensors (6 MiB, 10 MiB, 14 MiB, 512 KiB), retire, and reuse
        // with 0 new blocks and 0 retries.
        const uint64_t sizes[] = { 6 * MIB, 10 * MIB, 14 * MIB, 512 * KIB };
        uint64_t leases[4] = {0};
        int ok = 1;
        for (int i = 0; i < 4; i++) {
            ok &= rdna4hb_alloc_ex(&hb, sizes[i], 256, 1, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_OK &&
                  res.block == blk;
            leases[i] = res.lease;
        }
        CHECK("single-slab 38 MiB fits all 4 heterogeneous tensors in 1 block",
              ok && hb.nblk == 1 && hb.backing == 38 * MIB,
              "ok=%d nblk=%zu backing=%llu", ok, hb.nblk, (unsigned long long)hb.backing);
        for (int i = 0; i < 4; i++) rdna4hb_release(&hb, leases[i], 1);
        rdna4hb_reap(&hb, 1);
        // Immediate reuse by a 20 MiB tensor succeeds in the same slab (no RDNA4HB_R_RETRY).
        CHECK("single-slab 38 MiB reuses slab for 20 MiB tensor without eviction",
              rdna4hb_alloc_ex(&hb, 20 * MIB, 256, 1, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_OK &&
                  res.block == blk && res.offset == 0 && hb.nblk == 1,
              "blk=%llu off=%llu", (unsigned long long)res.block, (unsigned long long)res.offset);
        rdna4hb_release(&hb, res.lease, 2);
        CHECK("single-slab pending_reap tracks active release before reap",
              hb.pending_reap == 1 && hb.dedicated_leases == 0 && hb.retired_ownerless == 0,
              "pending=%llu ded=%llu ownerless=%llu",
              (unsigned long long)hb.pending_reap, (unsigned long long)hb.dedicated_leases,
              (unsigned long long)hb.retired_ownerless);
        CHECK("single-slab reap at earlier serial leaves pending intact and caches serial",
              rdna4hb_reap(&hb, 1) == 0 && hb.pending_reap == 1 && hb.last_reap_completed == 1,
              "pending=%llu last=%llu", (unsigned long long)hb.pending_reap,
              (unsigned long long)hb.last_reap_completed);
        CHECK("single-slab reap at serial 2 drains pending_reap to 0",
              rdna4hb_reap(&hb, 2) == 1 && hb.pending_reap == 0 && hb.last_reap_completed == 2,
              "pending=%llu last=%llu", (unsigned long long)hb.pending_reap,
              (unsigned long long)hb.last_reap_completed);
        // Purgeable Empty reclaim still frees the empty slab cleanly (backing -> 0).
        rdna4hb_reclaim rec;
        CHECK("single-slab empty purge reclaims slab cleanly",
              rdna4hb_take_reclaimable_ex(&hb, 0, &rec) && rec.id == blk && hb.backing == 0 && hb.nblk == 0,
              "backing=%llu nblk=%zu", (unsigned long long)hb.backing, hb.nblk);
        rdna4hb_destroy(&hb);
    }

    // 2. Large (>64 MiB) Private automatic single-slab heaps keep slabs up to
    //    RDNA4HB_MAX_NORMAL (256 MiB) warm across iterations with 2 MiB huge-page
    //    alignment, while still reclaiming cleanly on explicit empty purge.
    {
        rdna4hb_heap hb;
        const uint64_t heapSz = 102 * MIB;
        rdna4hb_init(&hb, heapSz, RDNA4HB_MAX_NORMAL);
        rdna4hb_enable_single_slab(&hb);
        rdna4hb_res res = {0};
        CHECK("102 MiB Private single-slab alloc is non-exclusive and 2 MiB-aligned",
              rdna4hb_alloc_ex(&hb, heapSz, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_NEED_BLOCK &&
                  !res.exclusive && !res.dedicated &&
                  res.block_size == heapSz && (res.block_size % RDNA4HB_HUGE_PAGE) == 0,
              "excl=%u ded=%u block_size=%llu", res.exclusive, res.dedicated, (unsigned long long)res.block_size);
        uint64_t blk = 0;
        CHECK("102 MiB add warm slab block",
              rdna4hb_add_block(&hb, res.block_size, 0, 0, 0, res.exclusive, 0, (void *)0x720, NULL, &blk),
              "add_block");
        CHECK("102 MiB first lease binds inside warm slab",
              rdna4hb_alloc_ex(&hb, heapSz, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_OK &&
                  res.block == blk && res.offset == 0,
              "blk=%llu off=%llu", (unsigned long long)res.block, (unsigned long long)res.offset);
        rdna4hb_release(&hb, res.lease, 1);
        rdna4hb_reap(&hb, 1);
        rdna4hb_reclaim rec = {0};
        CHECK("102 MiB warm slab retained under keep_slabs=1",
              !rdna4hb_take_reclaimable_ex(&hb, 1, &rec) && hb.nblk == 1 && hb.backing == heapSz,
              "nblk=%zu backing=%llu", hb.nblk, (unsigned long long)hb.backing);
        CHECK("102 MiB next iteration reuses warm slab with zero new Vulkan allocs",
              rdna4hb_alloc_ex(&hb, heapSz, 65536, 4096, 1, 0, 0, 0, 0, NULL, &res) == RDNA4HB_R_OK &&
                  res.block == blk && res.offset == 0 && hb.nblk == 1,
              "blk=%llu off=%llu nblk=%zu", (unsigned long long)res.block, (unsigned long long)res.offset, hb.nblk);
        rdna4hb_release(&hb, res.lease, 2);
        rdna4hb_reap(&hb, 2);
        CHECK("102 MiB empty purge (keep_slabs=0) reclaims warm slab cleanly",
              rdna4hb_take_reclaimable_ex(&hb, 0, &rec) && rec.id == blk && hb.nblk == 0 && hb.backing == 0,
              "nblk=%zu backing=%llu", hb.nblk, (unsigned long long)hb.backing);
        rdna4hb_destroy(&hb);

        CHECK("single-slab target caps at 256 MiB and preserves 2 MiB alignment",
              rdna4hb_single_slab_target(512 * MIB, RDNA4HB_MAX_NORMAL, 1 * MIB, 512 * MIB) == 256 * MIB &&
                  rdna4hb_single_slab_target(512 * MIB, RDNA4HB_MAX_NORMAL, 1 * MIB, 256 * MIB) == 256 * MIB &&
                  rdna4hb_single_slab_target(128 * MIB, RDNA4HB_MAX_NORMAL, 1 * MIB, 128 * MIB) == 128 * MIB &&
                  rdna4hb_single_slab_target(102 * MIB, RDNA4HB_MAX_NORMAL, 102 * MIB, 102 * MIB) == 102 * MIB &&
                  rdna4hb_single_slab_target(10 * MIB, RDNA4HB_MAX_NORMAL, 256 * KIB, 10 * MIB) == 10 * MIB &&
                  rdna4hb_single_slab_target(2 * MIB, RDNA4HB_MAX_NORMAL, 64 * KIB, 2 * MIB) == 2 * MIB &&
                  rdna4hb_single_slab_target(512 * MIB, RDNA4HB_MAX_NORMAL, 1 * MIB, 5 * MIB) == 4 * MIB &&
                  rdna4hb_single_slab_target(2 * MIB, RDNA4HB_MAX_NORMAL, 4 * MIB, 2 * MIB) == 0,
              "single_slab_target");
    }

    // 3. O(1) buffer heap size/align fast path matches rdna4ha_query_extent exactly.
    {
        const uint64_t lens[] = { 1, 15, 16, 17, 255, 256, 4096, 65536, 10 * MIB + 3 };
        int match = 1;
        for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
            uint64_t fs = 0, fa = 0, rs = 0, ra = 0;
            const uint64_t mr_size = rdna4ha_alup(lens[i], 16);
            match &= rdna4ha_buffer_query_fast(lens[i], 16, 1, &fs, &fa) == 1 &&
                     rdna4ha_query_extent(mr_size, 16, 1, 0, 1, &rs, &ra) == 1 &&
                     fs == rs && fa == ra;
            match &= rdna4ha_buffer_query_fast(lens[i], 64, 4096, &fs, &fa) == 1 &&
                     rdna4ha_query_extent(rdna4ha_alup(lens[i], 64), 64, 4096, 0, 1, &rs, &ra) == 1 &&
                     fs == rs && fa == ra;
        }
        uint64_t bs = 0, ba = 0;
        CHECK("fast buffer query matches rdna4ha_query_extent and rejects invalid args",
              match &&
                  rdna4ha_buffer_query_fast(0, 16, 1, &bs, &ba) == 0 &&
                  rdna4ha_buffer_query_fast(64, 0, 1, &bs, &ba) == 0 &&
                  rdna4ha_buffer_query_fast(64, 24, 1, &bs, &ba) == 0 &&
                  rdna4ha_buffer_query_fast(UINT64_MAX, 16, 1, &bs, &ba) == 0,
              "match=%d", match);
    }
}

int main(void) {
    test_pf115_query_extent_and_alignment_parity();
    test_mediaanalysisd_shattered_2mib_and_3_to_7mib_heaps();
    test_inflight_safety_and_same_block_reuse_and_dedicated_fallback();
    test_live_retired_oversized_reuse_and_convergence();
    test_inflight_aliasable_min_pending_stamp();
    test_mixed_heap_usage_and_inflight_recovery_policy();
    test_warm_slab_retention_and_linear_eviction();
    test_private_single_slab_and_fast_buffer_query();
    test_source_pins();
    printf(fails ? "FAIL test-heap-alloc (%d of %d failed)\n"
                 : "PASS test-heap-alloc (%d checks)\n",
           fails ? fails : checks, checks);
    return fails ? 1 : 0;
}
