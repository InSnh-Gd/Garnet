// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for multi-session VMID allocation, submission owner
// attribution, budgeted GFX/KCQ hang recovery, host-system memory reservation,
// and WindowServer slot reservation invariants.

#include <array>
#include <cstdint>
#include <cstdio>

#include "garnet_multisession_pure.h"

namespace {

using namespace rdna4native;
using namespace rdna4native::g2;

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

void test_slot_picker_and_vmids(Suite &s) {
    s.check(latch_value(false, 0u) == kLatchOn && latch_value(true, 0u) == kLatchOff,
            "multi-session latch defaults ON");
    s.check(slots_in_use(true) == kMaxSessions && slots_in_use(false) == 1u, "slot count");
    s.check(vmid_of_slot(0u) == kNativeVmid && vmid_of_slot(7u) == kNativeVmid + 7u &&
            vmid_of_slot(8u) == kNativeVmid, "64 sessions multiplex onto 8 hardware VMIDs");

    std::array<uint8_t, kMaxSessions> st{};
    st.fill(kSlotFree);

    // Non-multi mode allows only slot 0
    s.check(open_pick(false, st.data(), 0u, false, false).slot == 0u, "single-session opens slot 0");
    s.check(open_pick(false, st.data(), 1u, false, false).rc == kExclusive, "single-session rejects second client");

    // G1 active blocks all multi-session opens
    s.check(open_pick(true, st.data(), 0u, false, true).rc == kExclusive, "active hang test blocks open");

    // Apps ON: last free slot is reserved for WindowServer when WS is not open
    st.fill(kSlotOpen);
    st[63] = kSlotFree;
    s.check(open_pick(true, st.data(), 63u, false, false, true, false).rc == kExclusive,
            "non-WS app refuses last slot reserved for WS");
    s.check(open_pick(true, st.data(), 63u, true, false, true, false).slot == 63u,
            "WS claims its reserved last slot");
    s.check(open_pick(true, st.data(), 63u, true, false, true, true).rc == kExclusive,
            "duplicate WS session refused");

    s.check(slot_after_close(true, true) == kSlotFree, "idle parked slot returns to Free");
    s.check(slot_after_close(true, false) == kSlotDead, "in-flight slot quarantined as Dead");
    s.check(slot_after_close(false, true) == kSlotDead, "unparked slot quarantined as Dead");

    // sess_wipe_keep_lock zeroes fields around lock while preserving lock
    struct DummySess {
        uint64_t a;
        uint64_t lock;
        uint64_t b;
    } sess{0x1111ull, 0xCAFEBABEull, 0x2222ull};
    sess_wipe_keep_lock(&sess);
    s.check(sess.a == 0ull && sess.lock == 0xCAFEBABEull && sess.b == 0ull, "sess_wipe_keep_lock preserves lock");
}

void test_owner_log_and_recovery(Suite &s) {
    OwnerLog log{};
    owner_note(log, 10u, 3u, 103u, 512u, 11u, 1000ull);
    owner_note(log, 11u, 4u, 104u, 640u, 12u, 2000ull);

    const Guilty g = guilty_of(log, 9u, 11u);
    s.check(g.known && g.seq == 10u && g.slot == 3u && g.sessId == 103u && g.vmid == 11u,
            "guilty_of identifies oldest unretired submission");
    s.check(!guilty_of(log, 11u, 11u).known, "no guilty when retired==emitted");
    s.check(!guilty_of(log, 0u, kOwnerN + 1u).known, "wrapped owner log reports unknown guilty");
    s.check(collateral(10u, 13u) == 3u, "collateral counts submissions queued behind guilty");

    // Recovery decisions & budget cap (kMaxAutoRecoveries == 3)
    s.check(stall_action_budgeted(true, true, 2u, true, false, false, false, 0u) == kStallRecover,
            "guilty app within budget triggers auto-recovery");
    s.check(stall_action_budgeted(true, true, 2u, true, true, false, false, 0u) == kStallLatch,
            "WS guilty latches instead of auto-recovering");
    s.check(stall_action_budgeted(true, true, 2u, true, false, false, false, kMaxAutoRecoveries) == kStallLatch,
            "exhausted recovery budget latches");
    s.check(kcq_stall_action_budgeted(false, true, 2u, true, false, false, false, 0u) == kStallLatch,
            "unmapped KCQ latches");

    // KCQ recovery pipeline order and failure short-circuits
    struct FakeKcqEnv {
        int fail_stage = 0;
        bool locked = false;
        int steps = 0;
        bool wake_gfxoff() { ++steps; return fail_stage != 1; }
        void lock_kcq() { locked = true; }
        void unlock_kcq() { locked = false; }
        void scrub_and_poison_guilty() { ++steps; }
        bool reset_and_unmap() { ++steps; return fail_stage != 2; }
        void clear_ring_state() { ++steps; }
        bool init_mqd() { ++steps; return fail_stage != 3; }
        bool remap_queue() { ++steps; return fail_stage != 4; }
        bool emit_probe() { ++steps; return fail_stage != 5; }
        bool wait_probe() { ++steps; return fail_stage != 6; }
    };

    FakeKcqEnv ok_env;
    s.check(kcq_recovery_exec(ok_env) == kKcqRecOk && !ok_env.locked && ok_env.steps == 8,
            "kcq_recovery_exec completes all 8 stages and unlocks");

    FakeKcqEnv fail_mqd;
    fail_mqd.fail_stage = 3;
    s.check(kcq_recovery_exec(fail_mqd) == kKcqRecMqdInitFailed && !fail_mqd.locked,
            "kcq_recovery_exec unlocks on MQD init failure");
}

void test_host_memory_budgets(Suite &s) {
    // 16 GiB RAM: min(16-2=14, 16*3/4=12) = 12 GiB
    s.check(host_sys_cap(16ull << 30) == (12ull << 30), "16 GiB host cap is 12 GiB");
    // 4 GiB RAM: min(4-2=2, 4*3/4=3) = 2 GiB
    s.check(host_sys_cap(4ull << 30) == (2ull << 30), "4 GiB host cap preserves 2 GiB reserve");
    s.check(host_effective_cap(0ull) == kSysGlobalCap, "unknown physMem falls back to 6 GiB");

    const uint64_t cap = 4ull << 30;
    s.check(host_reserve_ok(2ull << 30, 1ull << 30, 1ull << 30, cap), "reservation fits exact cap");
    s.check(!host_reserve_ok(2ull << 30, 1ull << 30, (1ull << 30) + 1ull, cap), "reservation exceeding cap refused");
    const HostCommit c = host_commit(1ull << 30, 512ull << 20, 512ull << 20);
    s.check(c.held == (1536ull << 20) && c.pending == 0ull, "host_commit moves pending into held");

    uint64_t resolved = 0u;
    s.check(own_wait_resolve(RDNA4N_SEQ_LAST, 50u, 42u, &resolved) == kOk && resolved == 42u,
            "SEQ_LAST resolves to session's own last seq");
    s.check(ctx_state2(false, true) == (RDNA4N_CTX_QUERY2_RESET | RDNA4N_CTX_QUERY2_GUILTY),
            "poisoned session sets RESET|GUILTY flags");

    // n1c_bo_free bounded flush retry and leak-classification policy.
    s.check(bofree_retry_flush(false, false, 0u), "bofree retries first transient wait/flush failure");
    s.check(bofree_retry_flush(false, false, kBoFreeFlushMaxAttempts - 2u), "bofree retries up to max attempts - 1");
    s.check(!bofree_retry_flush(false, false, kBoFreeFlushMaxAttempts - 1u), "bofree stops retrying at attempt ceiling");
    s.check(!bofree_retry_flush(false, true, 0u), "bofree does not retry after success");
    s.check(!bofree_retry_flush(true, false, 0u), "bofree never retries when GPU is hung");
    s.check(!bofree_release_leaks(false, true, true), "clean drain+flush reclaims normally");
    s.check(bofree_release_leaks(false, false, true), "failed drain fails closed to kRelLeak");
    s.check(bofree_release_leaks(false, true, false), "failed TLB flush fails closed to kRelLeak");
    s.check(bofree_release_leaks(true, true, true), "hung GPU fails closed to kRelLeak");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_slot_picker_and_vmids(s);
    test_owner_log_and_recovery(s);
    test_host_memory_budgets(s);
    std::printf("native_g2_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
