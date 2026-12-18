// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_framepath_test.cpp: Host ASan+UBSan unit tests for the freestanding
// Frame-Path pipeline latency analyzer (garnet_framepath_pure.h).

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "../src/amd/garnet_framepath_pure.h"

namespace {

int gFails = 0;

void check(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++gFails;
    }
}

bool near(double a, double b, double eps = 0.01) {
    return std::fabs(a - b) <= eps;
}

rdna4n_trace_record make_rec(uint32_t ev, uint32_t eng, uint32_t sess, uint32_t pid,
                             uint64_t hostNs, uint64_t seq, uint64_t arg0, uint64_t arg1,
                             uint32_t flags = 0u) {
    rdna4n_trace_record r {};
    r.event_type  = ev;
    r.engine_id   = eng;
    r.session_id  = sess;
    r.pid         = pid;
    r.host_abs_ns = hostNs;
    r.seqno       = seq;
    r.arg0        = arg0;
    r.arg1        = arg1;
    r.flags       = flags;
    return r;
}

void test_dual_display_zero_copy_and_vcn() {
    using namespace amdgpu::framepath;
    using namespace amdgpu::trace_ring;

    Analyzer az(0ull, false);

    // Display 0: 160 Hz (6.25 ms), Display 1: 120 Hz (8.333 ms)
    az.ingest(make_rec(RDNA4N_TRACE_EV_OTG_VBLANK, 0u, 0u, 0u, 1000000000ull, 1ull, 6250000ull, 6250000ull, 0u));
    az.ingest(make_rec(RDNA4N_TRACE_EV_OTG_VBLANK, 2u, 1u, 0u, 1001000000ull, 1ull, 8333333ull, 11000000ull, kTraceFlagVblLate));

    // VCN P010 decode -> 1.2 ms -> WindowServer GFX submit (accept 0.15 ms) -> GPU retire (2.5 ms) -> Zero-copy flip (0.045 ms)
    az.ingest(make_rec(RDNA4N_TRACE_EV_VCN_RETIRE, 0u, 5u, 420u, 1010000000ull, 10ull, 1800000ull, 0ull, 0u));
    az.ingest(make_rec(RDNA4N_TRACE_EV_GFX_SUBMIT, 0u, 1u, 214u, 1011200000ull, 100ull, 1ull, 150000ull, kTraceFlagSubmitWs));
    az.ingest(make_rec(RDNA4N_TRACE_EV_GFX_RETIRE, 0u, 1u, 214u, 1013700000ull, 100ull, 2500000ull, 0ull, kTraceFlagSubmitWs));
    az.ingest(make_rec(RDNA4N_TRACE_EV_OTG_FLIP,   0u, 0u, 0u,   1013900000ull, 1ull,  21ull, 45000ull, kTraceFlagFlipZeroCopy | kTraceFlagFlipDcc));

    // Kernel-internal GL2 inv submit must be excluded from user queue-accept stats.
    az.ingest(make_rec(RDNA4N_TRACE_EV_GFX_SUBMIT, 0u, 0u, 0u, 1014000000ull, 101ull, 0ull, 99999999ull, kTraceFlagGfxGl2Inv));

    // Secondary display copy fallback + SDMA pageon + held-busy retry + over-budget GPU retire (>= 6.25 ms) + timeout
    az.ingest(make_rec(RDNA4N_TRACE_EV_SDMA_RETIRE, 0u, 2u, 500u, 1015000000ull, 55ull, 900000ull, 0ull, 0u));
    az.ingest(make_rec(RDNA4N_TRACE_EV_OTG_FLIP,    1u, 2u, 0u,   1016000000ull, 2ull,  0ull, 1100000ull, kTraceFlagFlipCopied | kTraceFlagFlipPageon));
    az.ingest(make_rec(RDNA4N_TRACE_EV_OTG_FLIP,    1u, 2u, 0u,   1017000000ull, 3ull,  22ull, 20000ull, kTraceFlagFlipHeldBusy));
    az.ingest(make_rec(RDNA4N_TRACE_EV_GFX_SUBMIT,  0u, 1u, 214u, 1020000000ull, 102ull, 1ull, 250000ull, kTraceFlagSubmitWs));
    az.ingest(make_rec(RDNA4N_TRACE_EV_GFX_RETIRE,  0u, 1u, 214u, 1028500000ull, 102ull, 8500000ull, 0ull, kTraceFlagSubmitWs));
    az.ingest(make_rec(RDNA4N_TRACE_EV_KCQ_RETIRE,  0u, 0u, 0u,   1029000000ull, 77ull, 50000000ull, 0ull, kTraceFlagRetireTimeout));
    az.noteDroppedTotal(3ull);

    const WindowSummary s = az.summarizeWindow(1.0);
    check(s.budgetNs == 6250000ull, "auto budget picks fastest display (160 Hz -> 6.25 ms)");
    check(s.vcnToSubmit.count == 1ull && near(s.vcnToSubmit.avgMs, 1.20), "VCN->GFX submit correlation 1.20 ms");
    check(s.vcnDecode.count == 1ull && near(s.vcnDecode.avgMs, 1.80), "VCN decode avg 1.80 ms");
    check(s.queueAccept.count == 2ull && near(s.queueAccept.avgMs, 0.20), "queue accept excludes kernel GL2 inv");
    check(s.gpuComplete.count == 2ull && near(s.gpuComplete.avgMs, 5.50), "GPU complete avg (2.5 + 8.5)/2 = 5.5 ms");
    check(s.gpuCopy.count == 2ull && near(s.gpuCopy.avgMs, 1.00), "GPU copy aggregates SDMA (0.9) + copied flip (1.1)");
    check(s.zeroCopyFlip.count == 1ull && near(s.zeroCopyFlip.avgMs, 0.045, 0.005), "zero-copy flip latency 0.045 ms");
    check(s.gpuOverBudget == 1ull, "exactly 1 GPU retire >= 6.25 ms");
    check(s.gpuTimeouts == 1ull, "exactly 1 GPU timeout recorded");
    check(s.staleHeldFlips == 1ull, "exactly 1 held-busy flip recorded");
    check(s.droppedDelta == 3ull, "dropped delta tracked");

    check(s.displays[0].seen && s.displays[0].zeroCopyFlips == 1ull && s.displays[0].dccFlips == 1ull && s.displays[0].lateVblCount == 0ull,
          "display 0 zero-copy + DCC + 0 late VBL");
    check(s.displays[1].seen && s.displays[1].copyFlips == 1ull && s.displays[1].pageonFlips == 1ull &&
              s.displays[1].heldBusyFlips == 1ull && s.displays[1].lateVblCount == 1ull,
          "display 1 copy fallback + pageon + held-busy + 1 late VBL");

    check(s.latestHead.valid && s.latestHead.seqno == 102ull && s.latestHead.hasRetire &&
              near(static_cast<double>(s.latestHead.gpuRetireNs) / 1e6, 8.50),
          "latest head trace tracks seqno 102 retire");
}

void test_empty_vcn_and_ws_only_and_replay_wrap() {
    using namespace amdgpu::framepath;
    using namespace amdgpu::trace_ring;

    Analyzer az(16670000ull, /*wsOnly=*/true);
    // Non-WS submit/retire should be ignored in wsOnly mode.
    az.ingest(make_rec(RDNA4N_TRACE_EV_GFX_SUBMIT, 0u, 9u, 999u, 1000ull, 1ull, 1ull, 500000ull, 0u));
    az.ingest(make_rec(RDNA4N_TRACE_EV_GFX_RETIRE, 0u, 9u, 999u, 2000ull, 1ull, 20000000ull, 0ull, 0u));
    const WindowSummary s0 = az.summarizeWindow(1.0);
    check(s0.vcnToSubmit.count == 0ull, "VCN->submit is 0 (not captured) when no VCN activity");
    check(s0.queueAccept.count == 0ull && s0.gpuComplete.count == 0ull && s0.gpuOverBudget == 0ull,
          "wsOnly ignores non-WS submits and retires");

    // Push 300 WS submits to exercise replay ring wraparound (cap = 256).
    for (uint32_t i = 0u; i < 300u; ++i) {
        az.ingest(make_rec(RDNA4N_TRACE_EV_GFX_SUBMIT, 0u, 1u, 214u, 1000000ull + i * 1000ull,
                           1000ull + i, 1ull, 100000ull + (i % 10u) * 10000ull, kTraceFlagSubmitWs));
    }
    ReplayEntry buf[kMaxReplayEntries];
    const uint32_t n = az.copyReplay(buf, kMaxReplayEntries);
    check(n == kMaxReplayEntries, "replay ring saturates at kMaxReplayEntries");
    check(buf[0].seqno == 1044ull && buf[n - 1u].seqno == 1299ull, "replay ring keeps newest chronological entries");

    // Window reset preserves display timing while clearing per-window counters.
    az.resetWindow(3ull);
    az.noteDroppedTotal(5ull);
    const WindowSummary s1 = az.summarizeWindow(1.0);
    check(s1.queueAccept.count == 0ull && s1.droppedDelta == 2ull, "resetWindow clears window and deltas drops");
}

} // namespace

int main() {
    test_dual_display_zero_copy_and_vcn();
    test_empty_vcn_and_ws_only_and_replay_wrap();
    if (gFails != 0) {
        std::fprintf(stderr, "garnet_framepath_test FAILED (%d)\n", gFails);
        return 1;
    }
    std::printf("garnet_framepath_test PASS\n");
    return 0;
}
