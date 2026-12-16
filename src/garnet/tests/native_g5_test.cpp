// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for WindowServer-priority application credit
// scheduling: ring reservation, OwnerLog in-flight accounting, FIFO waiter
// fairness with stale self-healing, wait-step escalation, and stat telemetry.

#include <array>
#include <cstdint>
#include <cstdio>

#include "garnet_app_credit_pure.h"

namespace {

using namespace rdna4native;
using namespace rdna4native::g5;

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

void test_latches_and_ws_activity(Suite &s) {
    s.check(latch_value(false, 1u) == g2::kLatchOff && latch_value(true, 1u) == g2::kLatchOn,
            "credit latch requires explicit =1");
    s.check(on_effective(true, true) && !on_effective(true, false), "credit scheduler requires multi-session");
    s.check(credit_value(false, 3u) == 1u && credit_value(true, 0u) == 1u &&
            credit_value(true, 5u) == 1u && credit_value(true, 3u) == 3u, "credit value clamps to 1..4 default 1");
    s.check(args_ok(true, g2::kActSessStat, kStatPage) && !args_ok(true, g2::kActSessStat, 0u),
            "stat page 9 validation");

    s.check(ws_active(true, 1000ull, 1000ull + kWsWindowNs - 1ull), "WS active inside 100ms window");
    s.check(!ws_active(true, 1000ull, 1000ull + kWsWindowNs), "WS inactive at exact window boundary");
    s.check(!ws_active(false, 1000ull, 2000ull), "closed WS never active");
    s.check(!ws_active(true, 2000ull, 1000ull), "backwards clock treated as inactive");
}

void test_owner_log_and_fifo_fairness(Suite &s) {
    g2::OwnerLog log{};
    // Emit 4 entries: kernel(seq1), WS(seq2), appA(seq3), appB(seq4)
    auto rec = [&](uint64_t seq, uint16_t slot, uint32_t sess) {
        log.e[seq % g2::kOwnerN] = g2::OwnerEnt{seq, 0ull, 0ull, sess, slot, 0u, 0u};
    };
    rec(1u, g2::kOwnerKernel, 0u);
    rec(2u, 0u, 10u);  // WS session 10
    rec(3u, 1u, 20u);  // app session 20
    rec(4u, 2u, 30u);  // app session 30

    s.check(app_in_flight(log, 0u, 4u, 10u, 4u) == 2u, "counts only non-kernel non-WS in-flight submissions");
    s.check(ws_outstanding(log, 0u, 4u, 10u) == 1u, "counts WS outstanding submissions");
    s.check(app_in_flight(log, 0u, g2::kOwnerN + 1u, 10u, 3u) == 3u, "wrapped owner log fails closed to cap");

    // FIFO waiter ordering & stale entry self-healing
    uint64_t since[kMaxSessions]{};
    since_mark(since, 1u, 5000ull);
    since_mark(since, 1u, 9000ull);  // must not overwrite original timestamp
    s.check(since[1] == 5000ull, "since_mark preserves earliest timestamp");
    since_mark(since, 2u, 6000ull);
    s.check(!older_waiter(since, 1u, 7000ull), "slot 1 is oldest waiter");
    s.check(older_waiter(since, 2u, 7000ull), "slot 2 yields to older slot 1");
    s.check(older_waiter(since, 3u, 7000ull), "unmarked slot 3 yields to waiting slot 1");

    // Once slot 1 exceeds kSinceStaleNs, slot 2 no longer stalls behind it
    s.check(!older_waiter(since, 2u, 5000ull + kSinceStaleNs + 1ull), "stale waiter ignored after 9s");
    since_clear(since, 1u);
    s.check(since[1] == 0ull, "since_clear resets waiter slot");
}

void test_admission_wait_step_and_stats(Suite &s) {
    g2::OwnerLog log{};
    log.e[1u] = g2::OwnerEnt{1u, 0ull, 0ull, 20u, 1u, 0u, 0u};
    uint64_t since[kMaxSessions]{};

    AdmitIn in{};
    in.on = true;
    in.isWs = false;
    in.wsOpen = true;
    in.lastWsNs = 1000ull;
    in.nowNs = 2000ull;
    in.K = 1u;
    in.retired = 0u;
    in.emitted = 1u;
    in.wsSessId = 10u;
    in.freeDw = 2048u;
    in.needDw = 64u;
    in.since = since;
    in.slot = 2u;

    s.check(admission(log, in) == kWait, "active WS with app_in_flight==K defers app");

    in.isWs = true;
    s.check(admission(log, in) == kAdmit, "WS always admitted even when app credit saturated");
    in.isWs = false;

    // Retire app submission -> admitted if ring reserve (1024 dw) + slack satisfied
    in.retired = 1u;
    s.check(admission(log, in) == kAdmit, "admitted when in-flight drops below K and ring has reserve");

    in.freeDw = kReserveDw + 32u;
    in.needDw = 64u;
    s.check(admission(log, in) == kWait, "deferred when freeDw cannot preserve 1024-dw WS reserve");

    // Wait-step escalation (keep waiting -> stall check at wait cap -> give up at 8s)
    s.check(wait_step(1000ull, false) == kKeepWaiting, "early wait continues");
    s.check(wait_step(s1c::kWaitCapNs, false) == kStallNow, "triggers stall probe at wait cap");
    s.check(wait_step(s1c::kWaitCapNs, true) == kKeepWaiting, "continues after stall probe ran");
    s.check(wait_step(kG5WaitBoundNs, true) == kGiveUp, "gives up at 8s hard bound");

    // Stats accumulation & page-9 output layout
    Stat st{};
    stat_admit(st, 0ull);
    stat_admit(st, 4000000ull);
    stat_admit(st, 9000000ull);
    stat_timeout(st);

    StatView view{true, true, 2u, 1u, 3u, st, 15u};
    uint64_t out[g2::kOutN]{};
    stat_out(view, out);
    s.check(out[0] == g2::kStatOk && out[1] == kStatPage && out[2] == 7u && out[3] == 2u &&
            out[4] == 1u && out[5] == 3u && out[6] == 2u && out[7] == 13u &&
            out[8] == 9u && out[9] == 1u && out[10] == 3u && out[11] == 15u && out[12] == kReserveDw,
            "page-9 stat_out packs all fields accurately");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_latches_and_ws_activity(s);
    test_owner_log_and_fifo_fairness(s);
    test_admission_wait_step_and_stats(s);
    std::printf("native_g5_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
