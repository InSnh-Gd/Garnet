// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for SDMA v7 GCR_REQ packet emission, scanout mode-7
// scalar encoding, and VRAM source bounds / pool overlap exclusion.

#include <cstdint>
#include <cstdio>

#include "sdma_gcr.h"

namespace {

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

void test_gcr_packet_and_guards(Suite &s) {
    // GCR_REQ packet emission (5 dwords, exact opcode and GCR_CNTL split across dw2/dw3)
    uint32_t pkt[5]{};
    s.check(rdna4_sdma_gcr_req(nullptr) == 0u, "null pkt buffer returns 0");
    s.check(rdna4_sdma_gcr_req(pkt) == RDNA4_SDMA_GCR_REQ_DWORDS, "emits 5 dwords");
    s.check(pkt[0] == RDNA4_SDMA_OP_GCR_REQ && pkt[1] == 0u && pkt[4] == 0u, "header and reserved words");
    const uint32_t decoded_cntl = (pkt[2] >> 16) | ((pkt[3] & 0x7u) << 16);
    s.check(decoded_cntl == RDNA4_SDMA_GCR_CNTL, "GCR_CNTL bitfield split roundtrips exactly");

    // Mode-7 scalar roundtrip
    const uint64_t s_on = rdna4_scanout7_scalar(0x12345000ull, 1);
    const uint64_t s_off = rdna4_scanout7_scalar(0x12345000ull, 0);
    s.check(rdna4_scanout7_off(s_on) == 0x12345000ull && rdna4_scanout7_gcr(s_on) == 1u &&
            (s_on & RDNA4_SCANOUT_MODE_MASK) == 7u, "scanout7 scalar with GCR");
    s.check(rdna4_scanout7_off(s_off) == 0x12345000ull && rdna4_scanout7_gcr(s_off) == 0u,
            "scanout7 scalar without GCR");

    // Source range & pool overlap exclusion
    const uint64_t vram = 8ull << 30;
    const uint64_t pool_a = 0x01800000ull, pool_a_sz = 0x0E800000ull;
    const uint64_t pool_hi = 0x10000000ull, pool_hi_sz = 0x1F0000000ull;

    s.check(rdna4_gcr_src_reason(0x00100000ull, 0x100000ull, vram, pool_a, pool_a_sz, pool_hi, pool_hi_sz) == kRDNA4GcrSrcOk,
            "non-overlapping aligned VRAM source accepted");
    s.check(rdna4_gcr_src_reason(0x00100100ull, 0x1000u, vram, pool_a, pool_a_sz, pool_hi, pool_hi_sz) == kRDNA4GcrSrcAlign,
            "unaligned source refused");
    s.check(rdna4_gcr_src_reason(0x00100000ull, 0u, vram, pool_a, pool_a_sz, pool_hi, pool_hi_sz) == kRDNA4GcrSrcRange,
            "zero-byte source refused");
    s.check(rdna4_gcr_src_reason(vram - 0x1000u, 0x2000u, vram, pool_a, pool_a_sz, pool_hi, pool_hi_sz) == kRDNA4GcrSrcRange,
            "source past VRAM end refused");
    s.check(rdna4_gcr_src_reason(pool_a + 0x1000u, 0x1000u, vram, pool_a, pool_a_sz, pool_hi, pool_hi_sz) == kRDNA4GcrSrcOverlap,
            "source overlapping pool A refused");
    s.check(rdna4_gcr_src_reason(pool_hi, 0x1000u, vram, pool_a, pool_a_sz, pool_hi, pool_hi_sz) == kRDNA4GcrSrcOverlap,
            "source overlapping high pool refused");

    // Packet length totals with and without GCR_REQ
    s.check(rdna4_sdma_tiled_copy_dwords(1) == rdna4_sdma_tiled_copy_dwords(0) + RDNA4_SDMA_GCR_REQ_DWORDS,
            "tiled copy adds 5 dwords for GCR");
    s.check(rdna4_sdma_linear_copy_dwords(1) == rdna4_sdma_linear_copy_dwords(0) + RDNA4_SDMA_GCR_REQ_DWORDS,
            "linear copy adds 5 dwords for GCR");

    // Batch headroom accounting for COPY_LINEAR * maxOps + GCR_REQ + FENCE
    static const uint32_t kRingDws[] = {64u, 128u, 256u, 1024u};
    for (uint32_t ringDw : kRingDws) {
        const uint32_t maxOps = rdna4_sdma_linear_batch_max_ops(ringDw);
        const uint32_t usedDw = maxOps * RDNA4_SDMA_LINEAR_COPY_DWORDS +
                                RDNA4_SDMA_GCR_REQ_DWORDS + RDNA4_SDMA_FENCE_DWORDS;
        s.check(maxOps >= 1u && usedDw <= (ringDw >= 128u ? ringDw / 2u : ringDw),
                "linear batch max ops respects half-ring headroom with GCR_REQ");
    }
}

}  // namespace

int main() {
    Suite s;
    test_gcr_packet_and_guards(s);
    std::printf("sdma_gcr_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
