// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for G1 hang-injection harness and bounded MES queue
// recovery state machine.

#include <cstdint>
#include <cstdio>

#include "garnet_hang_recovery_pure.h"

namespace {

using namespace rdna4native::g1;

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

struct FakeHangEnv {
    uint64_t clock_ns = 0u;
    uint64_t retired_seq = 0u;
    bool latched = false;
    bool closed = false;
    bool retire_on_hang = false;
    uint32_t act_rc_reset = 0u;
    uint32_t act_rc_remap = 0u;
    bool probe_retires = true;
    bool probe_data_matches = true;
    uint32_t last_probe_magic = 0u;
    uint32_t notes = 0u;

    uint64_t now_ns() const { return clock_ns; }
    void relax(uint64_t) { clock_ns += 500000000ull; }
    uint32_t open_test() { return 0u; }
    uint32_t setup_bo() { return 0u; }
    void close_test(const char *) { closed = true; }
    ProbeSub submit_hang() {
        if (retire_on_hang) retired_seq = 1u;
        return ProbeSub{0u, 1u, 0u};
    }
    uint64_t retired() const { return retired_seq; }
    void latch_hang() { latched = true; }

    uint32_t act(uint32_t method, bool) {
        clock_ns += 1000000ull;
        if (method == kMethMesReset) return act_rc_reset;
        if (method == kMethRemap) return act_rc_remap;
        return 0u;
    }

    ProbeSub submit_probe(uint32_t idx) {
        last_probe_magic = probe_magic(idx);
        const uint64_t seq = retired_seq + 1u;
        if (probe_retires) retired_seq = seq;
        return ProbeSub{0u, seq, last_probe_magic};
    }

    uint32_t probe_data() const { return probe_data_matches ? last_probe_magic : 0xBAD00000u; }
    void note(const Attempt &) { ++notes; }
    void clear_latch() { latched = false; }
};

void test_decisions_and_helpers(Suite &s) {
    s.check(latch_value(false, 1u) == kLatchOff && latch_value(true, 1u) == kLatchOn, "G1 latch requires explicit =1");
    s.check(kActHangDiag == 104u && kActHangTest != 100u && !is_g1_action(100u),
            "hang actions do not collide with app verb 100");
    s.check(is_g1_action(kActHangDiag) && is_g1_action(kActHangTest) &&
            is_g1_action(kActHangRecover) && is_g1_action(kActHangStat),
            "all hang recovery action IDs admitted");
    s.check(args_ok(kActHangDiag, 0u) && args_ok(kActHangDiag, 2u) && !args_ok(kActHangDiag, 3u),
            "hang diag arg range 0..2");
    s.check(args_ok(kActHangTest, 1u) && !args_ok(kActHangTest, 2u), "hangtest arg must be 1");
    s.check(args_ok(kActHangRecover, 4u) && !args_ok(kActHangRecover, 5u), "recover method 0..4");

    // test_decide precedence
    s.check(test_decide(false, 1u, false, false, false, false) == kTestOff, "off refused");
    s.check(test_decide(true, 0u, false, false, false, false) == kTestBadMode, "bad mode refused");
    s.check(test_decide(true, 1u, false, false, true, false) == kTestWsSession, "WS session refused");
    s.check(test_decide(true, 1u, true, false, false, false) == kTestActive, "already active refused");
    s.check(test_decide(true, 1u, false, true, false, false) == kTestSessionOpen, "open session refused");
    s.check(test_decide(true, 1u, false, false, false, true) == kTestHung, "already hung refused");
    s.check(test_decide(true, 1u, false, false, false, false) == kTestOk, "clean idle state admitted");

    // recover_decide rules
    s.check(recover_decide(true, kMethRemap, true, true, 0u, 1u, false, false) == kRecRemapNeedsReset,
            "remap requires prior reset ack");
    s.check(recover_decide(true, kMethAuto, true, true, 0u, 2u, true, false) == kRecMesTimedOut,
            "timed-out MES refuses auto/reset/remap");
    s.check(recover_decide(true, kMethAbandon, true, true, 8u, 0u, true, false) == kRecOk,
            "abandon allowed even after MES timeout / max attempts");
    s.check(recover_decide(true, kMethAuto, true, true, 7u, 2u, false, false) == kRecTooMany,
            "planned steps exceeding kMaxAttempts refused");

    // Ring range wrap & PM4 WAIT_REG_MEM builder
    s.check(in_live_range(5u, 4u, 8u, 15u) && !in_live_range(9u, 4u, 8u, 15u), "linear live range");
    s.check(in_live_range(1u, 14u, 18u, 15u) && in_live_range(15u, 14u, 18u, 15u), "wrapped live range");
    s.check(unmap_after_reset(true, 0x5au) && !unmap_after_reset(true, 0x59u), "MES >= 0x5a unmaps after reset");

    uint32_t ib[7]{};
    s.check(emit_wait_never(ib, 0x123456789000ull) == 7u && ib[0] == 0xC0053C00u && ib[4] == kWaitRefNever,
            "emit_wait_never builds 7-dword WAIT_REG_MEM");
}

void test_hang_and_recover_flows(Suite &s) {
    // Hang test latches after 2s confirmation window
    {
        FakeHangEnv env;
        const TestRep rep = hangtest_run(env);
        s.check(rep.outcome == kTestHeld && env.latched && !env.closed, "unretired IB latches hang");
    }
    // Retiring IB does not latch hang and closes test session
    {
        FakeHangEnv env;
        env.retire_on_hang = true;
        const TestRep rep = hangtest_run(env);
        s.check(rep.outcome == kTestNotHung && !env.latched && env.closed, "retiring IB reports not hung");
    }
    // Auto recovery succeeds on MES reset + verified probe
    {
        FakeHangEnv env;
        env.latched = true;
        const RecoverRep rep = recover_run(env, kMethAuto, 0u);
        s.check(rep.outcome == kRecRecovered && rep.cleared && rep.n == 1u && rep.a[0].status == kAttVerified,
                "auto recovery clears hang on verified probe");
    }
    // Probe data mismatch prevents clearing hang and escalates to remap
    {
        FakeHangEnv env;
        env.latched = true;
        env.probe_data_matches = false;
        const RecoverRep rep = recover_run(env, kMethAuto, 0u);
        s.check(rep.outcome == kRecAllFailed && !rep.cleared && rep.n == 2u &&
                rep.a[0].status == kAttProbeData && rep.a[1].status == kAttProbeData,
                "corrupted probe data refuses to clear hang");
    }
    // MES timeout stops auto plan immediately without attempting remap
    {
        FakeHangEnv env;
        env.latched = true;
        env.act_rc_reset = kMesTimeoutRc;
        const RecoverRep rep = recover_run(env, kMethAuto, 0u);
        s.check(rep.outcome == kRecAllFailed && !rep.cleared && rep.n == 1u && rep.a[0].status == kAttActFailed,
                "MES timeout aborts escalation cleanly");
    }
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_decisions_and_helpers(s);
    test_hang_and_recover_flows(s);
    std::printf("native_g1_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
