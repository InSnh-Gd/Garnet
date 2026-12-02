// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for SDMA DCC initialization sequencing: verifying
// one-shot boot-time clear, opt-out latching, skip-without-latch when
// DeviceContext/GC base are unavailable, and restore invariants.

#include <cstdint>
#include <cstdio>

#include "amd/sdma_dcc.h"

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

struct SdmaDccInitModel {
    bool done = false;
    bool captured = false;
    uint32_t restore_val = 0u;
    uint32_t reg_val = RDNA4_DCC_DEFINED_MASK;
    uint32_t write_count = 0u;

    void run_default(bool has_dev, bool has_gc_base, bool arg_present, uint32_t arg_val) {
        if (done) return;
        if (!rdna4_sdma_dcc_default_on(arg_present ? 1u : 0u, arg_val)) {
            done = true;
            return;
        }
        if (!has_dev || !has_gc_base) {
            return;  // Leave done=false so later stage retries once MMIO is up
        }
        restore_val = reg_val;
        captured = true;
        reg_val = rdna4_sdma_dcc_cleared(reg_val);
        ++write_count;
        done = true;
    }
};

void test_sdma_dcc_init_ordering(Suite &s) {
    // 1. Early skip (missing DeviceContext or GC base) must NOT latch done, allowing retry on SDMAInit
    {
        SdmaDccInitModel m;
        m.run_default(false, false, false, 0u);
        s.check(!m.done && m.write_count == 0u, "missing dev skips without latching");
        m.run_default(true, false, false, 0u);
        s.check(!m.done && m.write_count == 0u, "unresolved GC base skips without latching");

        // SDMAInit succeeds -> clears COMP_EN once, captures original value, latches done
        m.run_default(true, true, false, 0u);
        s.check(m.done && m.captured && m.write_count == 1u &&
                (m.reg_val & RDNA4_DCC_NOPTE_COMP_EN_MASK) == 0u &&
                m.restore_val == RDNA4_DCC_DEFINED_MASK,
                "first ready call clears COMP_EN once and captures restore value");

        // Second call (e.g. from runStages) must be a no-op with zero extra writes
        m.run_default(true, true, false, 0u);
        s.check(m.write_count == 1u, "subsequent call performs no second MMIO write");
    }

    // 2. garnet-sdmadcc=0 opts out and latches done with zero MMIO writes
    {
        SdmaDccInitModel m;
        m.run_default(true, true, true, 0u);
        s.check(m.done && !m.captured && m.write_count == 0u && m.reg_val == RDNA4_DCC_DEFINED_MASK,
                "garnet-sdmadcc=0 opts out cleanly with 0 writes");
        s.check(rdna4_sdma_dcc_op(2u, m.captured ? 1 : 0) == kRDNA4DccOpRefused,
                "restore refused when opt-out skipped capture");
    }
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_sdma_dcc_init_ordering(s);
    std::printf("native_sdmaorder_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
