// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for RDNA 4 SDMA0_DCC_CNTL no-PTE compression bit
// decoding, selective COMP_EN clearing, and boot-arg opt-out semantics.

#include <cstdint>
#include <cstdio>

#include "sdma_dcc.h"

static_assert((RDNA4_DCC_FORCE_BYPASS_MASK | RDNA4_DCC_NOPTE_OVERRIDE_MASK | RDNA4_DCC_NOPTE_COMP_EN_MASK) ==
                  RDNA4_DCC_DEFINED_MASK,
              "SDMA DCC bitmasks must partition bits 0..16");
static_assert((RDNA4_DCC_NOPTE_OVERRIDE_MASK & RDNA4_DCC_NOPTE_COMP_EN_MASK) == 0u,
              "override and comp_en masks must not overlap");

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

void test_dcc_bitfields_and_ops(Suite &s) {
    // Clearing COMP_EN must preserve FORCE_BYPASS, OVERRIDE bits, and upper reserved bits
    const uint32_t sample = 0x55A00000u | RDNA4_DCC_DEFINED_MASK;
    const uint32_t cleared = rdna4_sdma_dcc_cleared(sample);
    s.check((cleared & RDNA4_DCC_NOPTE_COMP_EN_MASK) == 0u, "all 8 NOPTE COMP_EN bits cleared");
    s.check((cleared & RDNA4_DCC_FORCE_BYPASS_MASK) == RDNA4_DCC_FORCE_BYPASS_MASK, "FORCE_BYPASS preserved");
    s.check((cleared & RDNA4_DCC_NOPTE_OVERRIDE_MASK) == RDNA4_DCC_NOPTE_OVERRIDE_MASK, "OVERRIDE bits preserved");
    s.check((cleared & 0xFFFE0000u) == 0x55A00000u, "reserved upper bits preserved");

    // Per-set bit extractors across sets 0..3 and OOB set 4
    for (uint32_t set = 0u; set < 4u; ++set) {
        s.check(rdna4_sdma_dcc_rd_override(RDNA4_DCC_NOPTE_OVERRIDE_MASK, set) == 1u, "rd_override set");
        s.check(rdna4_sdma_dcc_wr_override(RDNA4_DCC_NOPTE_OVERRIDE_MASK, set) == 1u, "wr_override set");
        s.check(rdna4_sdma_dcc_rd_comp(RDNA4_DCC_NOPTE_COMP_EN_MASK, set) == 1u, "rd_comp set");
        s.check(rdna4_sdma_dcc_wr_comp(RDNA4_DCC_NOPTE_COMP_EN_MASK, set) == 1u, "wr_comp set");
        s.check(rdna4_sdma_dcc_rd_comp(cleared, set) == 0u && rdna4_sdma_dcc_wr_comp(cleared, set) == 0u,
                "cleared value zeroes rd/wr comp for every set");
    }
    s.check(rdna4_sdma_dcc_rd_override(0xFFFFFFFFu, 4u) == 0u &&
            rdna4_sdma_dcc_wr_comp(0xFFFFFFFFu, 4u) == 0u, "out-of-range set index returns 0");

    // Op dispatch and boot-arg default policy
    s.check(rdna4_sdma_dcc_op(0u, 0) == kRDNA4DccOpRead && rdna4_sdma_dcc_op(1u, 0) == kRDNA4DccOpSet,
            "read and set ops allowed without prior capture");
    s.check(rdna4_sdma_dcc_op(2u, 0) == kRDNA4DccOpRefused && rdna4_sdma_dcc_op(2u, 1) == kRDNA4DccOpRestore,
            "restore requires prior boot capture");
    s.check(rdna4_sdma_dcc_op(3u, 1) == kRDNA4DccOpRefused, "unknown op refused");

    s.check(rdna4_sdma_dcc_default_on(0u, 0u) == 1u && rdna4_sdma_dcc_default_on(1u, 1u) == 1u &&
            rdna4_sdma_dcc_default_on(1u, 0u) == 0u, "sdmadcc clear defaults ON unless garnet-sdmadcc=0");

    // Live GC 12.0.x boot default 0x0000aabe clears to 0x0000aaaa
    s.check(rdna4_sdma_dcc_cleared(0x0000aabeu) == 0x0000aaaau,
            "boot default 0x0000aabe clears COMP_EN bits to 0x0000aaaa");

    // GC 12.0.x BASE_IDX 0 dword offsets for SDMA0 and Navi 48 SDMA1 DCC_CNTL
    s.check(RDNA4_SDMA0_DCC_CNTL_OFF == 0x0034u && RDNA4_SDMA1_DCC_CNTL_OFF == 0x0634u &&
            RDNA4_SDMA1_DCC_CNTL_OFF != RDNA4_SDMA0_DCC_CNTL_OFF,
            "SDMA0 (0x0034) and Navi 48 SDMA1 (0x0634) DCC register offsets match GC 12.0.x");

    // Multi-SDMA completion gate (Navi 44 single SDMA0 vs Navi 48 SDMA0+SDMA1)
    s.check(rdna4_sdma_dcc_all_applied(1u, 0u, 0u) == 1u &&
            rdna4_sdma_dcc_all_applied(0u, 0u, 0u) == 0u &&
            rdna4_sdma_dcc_all_applied(1u, 1u, 0u) == 0u &&
            rdna4_sdma_dcc_all_applied(1u, 1u, 1u) == 1u,
            "SDMA DCC completion requires SDMA0 on Navi 44 and both SDMA0+SDMA1 on Navi 48");
}

}  // namespace

int main() {
    Suite s;
    test_dcc_bitfields_and_ops(s);
    std::printf("sdma_dcc_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
