// Host ASan+UBSan regression test for rdna4gfxoff::GuardState, 1000 ms delayed-idle
// AllowGfxOff hysteresis, SDMA7 zero-MMIO doorbell policy, and production guard pinning.
#include <cstdio>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

#include "amd/garnet_gfxoff_pure.h"

static int gRun = 0, gFail = 0;

static void check(bool ok, const char *name) {
    gRun++;
    if (!ok) {
        gFail++;
        std::printf("FAIL  %s\n", name);
    }
}

static std::string slurp(const std::string &path) {
    std::ifstream f(path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void test_boot_policy() {
    using namespace rdna4gfxoff;
    check(kGfxOffIdleDelayMs == 1000u, "idle hysteresis default is 1000 ms");
    check(gfxoff_hw_opt_in(false, 0u), "absent boot-arg defaults hardware GFXOFF ON");
    check(gfxoff_hw_opt_in(false, 1u), "absent boot-arg with nonzero value defaults hardware GFXOFF ON");
    check(!gfxoff_hw_opt_in(true, 0u), "garnet-gfxoff=0 kill-switch disables hardware GFXOFF");
    check(gfxoff_hw_opt_in(true, 1u), "garnet-gfxoff=1 keeps hardware GFXOFF ON");
    check(gfxoff_hw_opt_in(true, 2u), "garnet-gfxoff nonzero value keeps hardware GFXOFF ON");
    check(gfxoff_kill_switch_active(true, 0u), "garnet-gfxoff=0 activates kill-switch");
    check(!gfxoff_kill_switch_active(false, 0u), "absent boot-arg does not set kill-switch");
    check(!gfxoff_kill_switch_active(true, 2u), "nonzero boot-arg does not set kill-switch");

    // disabled_reason() distinguishes explicit garnet-gfxoff=0 ("kill-switch") from
    // enabled-but-not-armed ("blocked") and armed ("none").
    {
        GuardState gAbsent;
        gAbsent.configure(false, 0u, true);
        check(!gAbsent.kill_switch && !gAbsent.hw_enabled &&
              std::string(gAbsent.disabled_reason()) == "blocked",
              "absent garnet-gfxoff before arming reports blocked");
        check(gAbsent.arm_while_awake() &&
              std::string(gAbsent.disabled_reason()) == "none",
              "absent garnet-gfxoff arms by default and reports none");

        GuardState gKill;
        gKill.configure(true, 0u, true);
        check(gKill.kill_switch &&
              std::string(gKill.disabled_reason()) == "kill-switch",
              "explicit garnet-gfxoff=0 reports kill-switch");
        check(!gKill.arm_while_awake() &&
              std::string(gKill.disabled_reason()) == "kill-switch",
              "explicit garnet-gfxoff=0 refuses arming");

        GuardState gBlocked;
        gBlocked.configure(true, 1u, true);
        check(!gBlocked.kill_switch && !gBlocked.hw_enabled &&
              std::string(gBlocked.disabled_reason()) == "blocked",
              "garnet-gfxoff=1 before arming reports blocked");
        check(gBlocked.arm_while_awake() &&
              std::string(gBlocked.disabled_reason()) == "none",
              "garnet-gfxoff=1 after arming reports none");
    }

    check(sdma_use_bar2_doorbell_only(true, 0x1000ull, 0x2000ull),
          "SDMA7 uses BAR2-only doorbell when aperture covers [offs, offs+8)");
    check(!sdma_use_bar2_doorbell_only(false, 0x1000ull, 0x2000ull),
          "SDMA7 falls back only if BAR2 is unmapped");
    check(!sdma_use_bar2_doorbell_only(true, 0x1ffcul, 0x2000ull),
          "SDMA7 rejects out-of-range BAR2 doorbell");
    check(!sdma_use_bar2_doorbell_only(true, UINT64_MAX - 2ull, UINT64_MAX),
          "SDMA7 overflow-safe bounds check");
}

static void test_hysteresis_and_coalescing() {
    using namespace rdna4gfxoff;
    GuardState g;
    g.configure(true, 1u, /*hysteresis=*/true);
    check(g.arm_while_awake(), "arm succeeds when opt-in and awake");
    check(g.hw_enabled && g.hw_disallowed && !g.pending_allow, "arming does not send AllowGfxOff at boot");

    // First guard doesn't need a mailbox round trip because no Allow was sent.
    Action a = g.request(false, true);
    check(a == Action::None && g.disallow_count == 1u && g.hw_disallowed, "first acquire keeps GC awake");

    // Nested 1 -> 2 -> 1 -> 2 -> 1 causes zero SMU traffic
    check(g.request(false, true) == Action::None && g.disallow_count == 2u, "nested acquire 1->2");
    check(g.request(true, true) == Action::None && g.disallow_count == 1u, "nested release 2->1");
    check(g.disallow_ops == 0u && g.allow_ops == 0u, "no SMU ops on nested transitions");

    // 1 -> 0 schedules 1000 ms delayed AllowGfxOff instead of synchronous SendAllow
    a = g.request(true, true);
    check(a == Action::ScheduleAllow && g.pending_allow && g.idle_timer_arms == 1u,
          "1->0 with hysteresis schedules deferred AllowGfxOff");
    check(g.hw_disallowed && g.allow_ops == 0u, "GC remains disallowed while timer pending");

    // Rapid re-acquire before 1000 ms cancels pending timer with zero SMU traffic
    a = g.request(false, true);
    check(a == Action::None && !g.pending_allow && g.disallow_count == 1u && g.idle_timer_cancels == 1u,
          "re-acquire during 1000 ms window cancels deferred allow with zero SMU traffic");
    check(g.disallow_ops == 0u, "zero DisallowGfxOff sent during coalesced burst");

    // Release again, then simulate a nested callback guard pushing allow_deadline forward
    a = g.request(true, true);
    check(a == Action::ScheduleAllow && g.pending_allow, "second 1->0 schedules timer");
    g.allow_deadline = 1000000000ull + 250000000ull;
    check(g.on_idle_timer(true, 1000000000ull) == Action::None && g.pending_allow,
          "callback blocked before cancellation cannot consume the newer deadline");
    check(g.pending_allow_rearm_ms(true, 1000000000ull) == 250u,
          "pending_allow_rearm_ms returns exact remaining ms when allow_deadline is in the future");
    check(g.pending_allow_rearm_ms(true, g.allow_deadline - 1ull) == 1u,
          "pending_allow_rearm_ms rounds sub-millisecond remainder up to 1 ms");
    check(g.pending_allow_rearm_ms(true, g.allow_deadline - 1000001ull) == 2u,
          "pending_allow_rearm_ms rounds fractional milliseconds up");
    g.allow_deadline = UINT64_MAX;
    check(g.pending_allow_rearm_ms(true, 0ull) == kGfxOffIdleDelayMs,
          "pending_allow_rearm_ms clamps huge future deadlines safely without overflow");
    check(g.pending_allow_rearm_ms(false, 0ull) == 0u,
          "pending_allow_rearm_ms returns 0 when SMU is offline");
    g.allow_deadline = 1250000000ull;
    check(g.pending_allow_rearm_ms(true, 1250000000ull) == 0u,
          "pending_allow_rearm_ms returns 0 once allow_deadline is reached");
    a = g.on_idle_timer(true, 1250000000ull);
    check(a == Action::SendAllow && !g.pending_allow, "idle timer triggers SendAllow");
    g.commit(a, true);
    check(!g.hw_disallowed && g.allow_ops == 1u, "AllowGfxOff committed after idle delay");

    // Stale timer firing while re-acquired or faulted is ignored safely
    a = g.request(false, true);
    check(a == Action::SendDisallow, "next 0->1 after allow sends DisallowGfxOff");
    g.commit(a, true);
    check(g.disallow_count == 1u && g.hw_disallowed && g.disallow_ops == 1u, "disallowed committed");
    check(g.on_idle_timer(true, 1300000000ull) == Action::None, "stale timer ignored while guard held");
    check(g.pending_allow_rearm_ms(true, 0ull) == 0u,
          "pending_allow_rearm_ms returns 0 while disallow_count > 0");
}

static void test_underflow_and_fault_latch() {
    using namespace rdna4gfxoff;
    GuardState g;
    g.configure(true, 1u, /*hysteresis=*/false);
    check(g.arm_while_awake(), "arm succeeds");

    // Unmatched release at refcount 0
    check(g.request(true, true) == Action::Underflow && g.underflow_count == 1u && g.disallow_count == 0u,
          "underflow at refcount 0 refused without wrapping");

    // Disallow failure latches faulted (fail-closed)
    (void)g.request(false, true);
    g.commit(g.request(true, true), true);
    Action a = g.request(false, true);
    check(a == Action::SendDisallow, "0->1 sends Disallow");
    g.commit(a, false);
    check(g.faulted && g.fault_count == 1u && g.disallow_count == 0u,
          "failed Disallow latches faulted and leaves disallow_count 0");
    check(g.request(false, true) == Action::Faulted, "subsequent acquire stays faulted");
    check(g.on_idle_timer(true, 100u) == Action::None, "idle timer refuses when faulted");
    check(!g.arm_while_awake(), "re-arming refused once faulted");

    // Teardown while active
    GuardState g2;
    g2.configure(true, 1u, false);
    check(g2.arm_while_awake(), "g2 armed");
    (void)g2.request(false, true);
    g2.commit(g2.request(true, true), true);
    check(g2.disable_hw() == Action::SendDisallow && !g2.hw_enabled && !g2.hw_disallowed,
          "teardown while GFXOFF active returns SendDisallow");
    g2.finish_disable(true);
    check(g2.disable_hw() == Action::None, "second teardown is idempotent");
}

static void test_unconfirmed_power_transition() {
    using namespace rdna4gfxoff;
    GuardState state;
    state.configure(true, 1u, false);
    state.arm_while_awake();
    (void)state.request(false, true);
    state.commit(state.request(true, true), false);
    check(!state.hw_disallowed && state.request(false, true) == Action::SendDisallow,
          "failed Allow leaves GC unproven until a new Disallow is acknowledged");
    check(state.disable_hw() == Action::SendDisallow && !state.hw_disallowed,
          "teardown cannot assume GC is awake before Disallow completes");
    check(state.disable_hw() == Action::SendDisallow,
          "unconfirmed teardown remains unsafe on a second attempt");
    state.finish_disable(false);
    check(state.request(false, true) == Action::Faulted,
          "lost Disallow acknowledgement blocks GC even after deactivating GFXOFF");
}

static void test_slow_allow_circuit_breaker() {
    using namespace rdna4gfxoff;
    check(kGfxOffLateThreshUs == 500000ull && kGfxOffLateMax == 3u,
          "slow AllowGfxOff threshold is 500 ms with 3-strike latch");

    GuardState g;
    g.configure(true, 1u, /*hysteresis=*/false);
    check(g.arm_while_awake(), "arm for circuit breaker test");

    // Exact 500 ms boundary is NOT a late strike.
    (void)g.request(false, true);
    g.commit(g.request(true, true), true);
    check(g.note_allow_latency_us(500000ull) == Action::None &&
          g.late_allow_count == 0u && !g.late_disabled && g.max_allow_us == 500000ull,
          "500000 us reply is within bound and does not increment late counter");

    // Strike 1 and strike 2 (> 500 ms) increment counter without tripping breaker.
    check(g.note_allow_latency_us(500001ull) == Action::None &&
          g.late_allow_count == 1u && !g.late_disabled && g.hw_enabled,
          "1st slow AllowGfxOff increments late counter without tripping");
    check(g.note_allow_latency_us(600000ull) == Action::None &&
          g.late_allow_count == 2u && !g.late_disabled && g.hw_enabled &&
          std::string(g.disabled_reason()) == "none",
          "2nd slow AllowGfxOff increments late counter without tripping");

    // Strike 3 trips boot-lifetime circuit breaker and requests DisallowGfxOff.
    check(g.note_allow_latency_us(750000ull) == Action::SendDisallow &&
          g.late_allow_count == 3u && g.late_disabled && !g.hw_enabled &&
          g.max_allow_us == 750000ull &&
          std::string(g.disabled_reason()) == "late-allow-breaker",
          "3rd slow AllowGfxOff latches late_disabled and demands DisallowGfxOff");

    // Clean DisallowGfxOff leaves GC awake and permanently disables AllowGfxOff without faulting.
    g.finish_disable(true);
    check(g.hw_disallowed && !g.faulted && !g.arm_while_awake(),
          "breaker disable keeps GC awake and blocks re-arming for this boot");
    check(g.request(false, true) == Action::None && g.disallow_count == 1u,
          "subsequent guard acquire succeeds with zero SMU traffic after breaker");
    check(g.request(true, true) == Action::None && g.disallow_count == 0u && g.hw_disallowed,
          "subsequent guard release never re-allows GFXOFF after breaker");
    check(g.on_idle_timer(true, 1000000ull) == Action::None,
          "idle timer never re-allows GFXOFF after breaker");

    // Failed DisallowGfxOff during breaker disable latches faulted fail-closed.
    GuardState gFail;
    gFail.configure(true, 1u, false);
    gFail.arm_while_awake();
    (void)gFail.request(false, true);
    gFail.commit(gFail.request(true, true), true);
    (void)gFail.note_allow_latency_us(600000ull);
    (void)gFail.note_allow_latency_us(600000ull);
    check(gFail.note_allow_latency_us(600000ull) == Action::SendDisallow, "breaker triggers disallow");
    gFail.finish_disable(false);
    check(gFail.faulted && gFail.request(false, true) == Action::Faulted,
          "failed breaker DisallowGfxOff latches fail-closed faulted state");
}

static void test_nested_raii_error_unwind_and_nonblocking() {
    using namespace rdna4gfxoff;

    // 1. RAII error-path unwind and deep nesting stay balanced with zero refcount drift.
    struct LocalGuard {
        GuardState &st;
        bool        acquired { false };
        bool        smuOk    { true };
        explicit LocalGuard(GuardState &s, bool ok = true) : st(s), smuOk(ok) {
            const Action a = st.request(false, true);
            if (a == Action::None) {
                acquired = true;
            } else if (a == Action::SendDisallow) {
                st.commit(a, smuOk);
                acquired = smuOk;
            }
        }
        ~LocalGuard() {
            if (!acquired) return;
            const Action a = st.request(true, true);
            if (a == Action::SendAllow) {
                st.commit(a, true);
            }
        }
    };

    GuardState g;
    g.configure(true, 1u, /*hysteresis=*/true);
    check(g.arm_while_awake(), "arm for RAII error-unwind test");

    auto simulatedDiagOp = [&](bool failMidway, bool smuOk) -> bool {
        LocalGuard outer(g, smuOk);
        if (!outer.acquired) return false;
        {
            LocalGuard inner1(g, smuOk);
            if (!inner1.acquired) return false;
            {
                LocalGuard inner2(g, smuOk);
                if (!inner2.acquired) return false;
                if (failMidway) return false; // early return must unwind all 3 levels
            }
        }
        return true;
    };

    check(!simulatedDiagOp(/*failMidway=*/true, /*smuOk=*/true), "simulated diag failure returns false");
    check(g.disallow_count == 0u && g.pending_allow && g.idle_timer_arms == 1u &&
          g.underflow_count == 0u && g.fault_count == 0u,
          "early-return RAII unwind restores disallow_count to 0 and arms idle timer");

    // Repeated nested enter/exit bursts coalesce while timer pending with zero SMU traffic.
    for (int i = 0; i < 64; ++i) {
        check(simulatedDiagOp(/*failMidway=*/(i & 1) != 0, /*smuOk=*/true) == ((i & 1) == 0),
              "alternating ok/error diag ops return expected status");
    }
    check(g.disallow_count == 0u && g.disallow_ops == 0u && g.allow_ops == 0u &&
          g.idle_timer_cancels == 64u && g.idle_timer_arms == 65u &&
          g.underflow_count == 0u,
          "64 nested bursts coalesce with zero SMU traffic and zero refcount drift");

    // Let idle timer enter GFXOFF sleep, then verify non-blocking IRQ-safe acquire behavior.
    g.allow_deadline = 1000ull;
    const Action allowAct = g.on_idle_timer(true, 1000ull);
    check(allowAct == Action::SendAllow, "idle timer transitions to SendAllow");
    g.commit(allowAct, true);
    check(!g.hw_disallowed && g.allow_ops == 1u && g.disallow_count == 0u,
          "GC entered GFXOFF sleep cleanly");

    // 2. try_acquire_nonblocking() MUST refuse without faulting when GC is asleep in GFXOFF.
    check(g.try_acquire_nonblocking() == Action::SendDisallow &&
          !g.faulted && g.fault_count == 0u && g.disallow_count == 0u && !g.hw_disallowed,
          "non-blocking acquire refuses asleep GC without latching faulted or bumping refcount");

    // Normal sleepable guard still wakes GC cleanly after non-blocking deferral.
    {
        LocalGuard wake(g, true);
        check(wake.acquired && g.hw_disallowed && g.disallow_count == 1u && g.disallow_ops == 1u,
              "sleepable guard wakes GC after non-blocking deferral");
        // Nested non-blocking acquire while GC is awake succeeds immediately.
        check(g.try_acquire_nonblocking() == Action::None && g.disallow_count == 2u,
              "non-blocking acquire succeeds when GC already disallowed (nested 1->2)");
        check(g.request(true, true) == Action::None && g.disallow_count == 1u,
              "matching release restores depth 2->1");
    }
    check(g.disallow_count == 0u && g.pending_allow, "outer wake guard released to pending_allow");

    // Non-blocking acquire during pending_allow window cancels pending allow with zero SMU ops.
    const uint32_t prevCancels = g.idle_timer_cancels;
    check(g.try_acquire_nonblocking() == Action::None && !g.pending_allow &&
          g.disallow_count == 1u && g.idle_timer_cancels == prevCancels + 1u &&
          g.disallow_ops == 1u,
          "non-blocking acquire during pending_allow window cancels timer with zero SMU traffic");
    check(g.request(true, true) == Action::ScheduleAllow && g.disallow_count == 0u && g.pending_allow,
          "release after non-blocking acquire reschedules idle allow cleanly");

    // Non-blocking acquire when faulted returns Action::Faulted without mutating refcount.
    g.faulted = true;
    check(g.try_acquire_nonblocking() == Action::Faulted && g.disallow_count == 0u,
          "non-blocking acquire fails closed when guard is faulted");
}

static void test_guard_needed_fast_bypass_predicate() {
    using namespace rdna4gfxoff;

    // Disarmed (blocked) and explicit kill-switch states allow lock-free bypass
    // whenever GC is awake, refcount is 0, and no sleep/wake/quarantine fence is active.
    GuardState g;
    g.configure(false, 0u, true);
    check(!g.guard_needed(false, false, false),
          "unarmed awake state with balanced refcount allows lock-free bypass");
    check(g.guard_needed(true, false, false), "sleepPending disables lock-free bypass");
    check(g.guard_needed(false, true, false), "wakeUnverified disables lock-free bypass");
    check(g.guard_needed(false, false, true), "powerQuarantined disables lock-free bypass");

    g.configure(true, 0u, true);
    check(!g.guard_needed(false, false, false), "kill-switch awake state allows lock-free bypass");

    // Persistent disallow_count holders (e.g. MES UMQs) must NOT defeat the lock-free bypass
    // while GFXOFF is inactive (!hw_enabled && hw_disallowed).
    g.disallow_count = 2u;
    check(!g.guard_needed(false, false, false),
          "persistent disallow_count keeps lock-free bypass active when GFXOFF is OFF");
    g.disallow_count = 0u;
    g.pending_allow = true;
    check(g.guard_needed(false, false, false), "pending_allow disables bypass");
    g.pending_allow = false;
    g.hw_disallowed = false;
    check(g.guard_needed(false, false, false), "asleep GC (!hw_disallowed) disables bypass");
    g.hw_disallowed = true;
    g.faulted = true;
    check(g.guard_needed(false, false, false), "faulted guard disables bypass");

    // Armed GFXOFF with hysteresis allows lock-free awake fast path while awake,
    // and disables it when asleep, faulted, sleeping, or quarantined.
    g.configure(true, 1u, true);
    check(g.arm_while_awake(), "arm GFXOFF with hysteresis");
    check(g.guard_needed(false, false, false) && g.fast_path_allowed(false, false, false),
          "armed GFXOFF with hysteresis enables lock-free awake fast path while GC is awake");
    check(!g.fast_path_allowed(true, false, false) &&
          !g.fast_path_allowed(false, true, false) &&
          !g.fast_path_allowed(false, false, true),
          "sleep/wake/quarantine disables lock-free awake fast path");
    g.hw_disallowed = false;
    check(!g.fast_path_allowed(false, false, false), "asleep GC disables lock-free awake fast path");
    g.hw_disallowed = true;
    g.faulted = true;
    check(!g.fast_path_allowed(false, false, false), "faulted guard disables lock-free awake fast path");

    // Armed GFXOFF without hysteresis keeps fast_path_allowed=false so synchronous 1->0 AllowGfxOff
    // never races a fast-path reader; 3-strike slow-Allow breaker restores full bypass.
    g.configure(true, 1u, false);
    check(g.arm_while_awake(), "arm GFXOFF");
    check(g.guard_needed(false, false, false) && !g.fast_path_allowed(false, false, false),
          "armed GFXOFF without hysteresis requires SmuSeq guard");
    (void)g.request(false, true);
    g.commit(g.request(true, true), true);
    (void)g.note_allow_latency_us(600000ull);
    (void)g.note_allow_latency_us(600000ull);
    check(g.note_allow_latency_us(600000ull) == Action::SendDisallow, "3rd strike trips breaker");
    check(g.guard_needed(false, false, false),
          "breaker requires guard until DisallowGfxOff confirms GC is awake");
    g.finish_disable(true);
    check(!g.guard_needed(false, false, false),
          "post-breaker awake state restores lock-free bypass");

    // Atomic fast-path state word transitions (OPEN, ACTIVITY, active count).
    volatile uint64_t fastState = 0ull;
    check(!gfxoff_fast_try_acquire(&fastState, true), "closed fastState refuses acquire");
    gfxoff_fast_set_open(&fastState, true);
    check(gfxoff_fast_try_acquire(&fastState, true) &&
          gfxoff_fast_try_acquire(&fastState, false) &&
          (fastState & kGfxOffFastCountMask) == 2ull &&
          (fastState & kGfxOffFastActivityBit) != 0ull,
          "open fastState acquires nested fast-path readers and latches ACTIVITY");
    // Closing FAST_OPEN preserves active count in bits [31:0].
    gfxoff_fast_set_open(&fastState, false);
    check(!gfxoff_fast_try_acquire(&fastState, true) &&
          (fastState & kGfxOffFastCountMask) == 2ull,
          "closing FAST_OPEN blocks new readers without clobbering active count");
    gfxoff_fast_set_open(&fastState, true);
    check(!gfxoff_fast_try_close_for_allow(&fastState),
          "try_close_for_allow refuses while active readers exist");
    gfxoff_fast_set_open(&fastState, true);
    gfxoff_fast_release(&fastState);
    gfxoff_fast_release(&fastState);
    check((fastState & kGfxOffFastCountMask) == 0ull, "releases drain active count to 0");
    // Set ACTIVITY via one brief acquire/release, then verify try_close_for_allow defers once
    // and succeeds on the quiet second check.
    check(gfxoff_fast_try_acquire(&fastState, true), "brief acquire sets ACTIVITY");
    gfxoff_fast_release(&fastState);
    check(!gfxoff_fast_try_close_for_allow(&fastState),
          "try_close_for_allow defers once when ACTIVITY was latched");
    gfxoff_fast_set_open(&fastState, true);
    check(gfxoff_fast_try_close_for_allow(&fastState) && (fastState & kGfxOffFastOpenBit) == 0ull,
          "quiet try_close_for_allow closes FAST_OPEN for safe AllowGfxOff");
}

static void test_production_pins(const std::string &srcRoot) {
    const std::string s1b  = slurp(srcRoot + "/src/amd/native_s1b.cpp");
    const std::string vm   = slurp(srcRoot + "/src/amd/garnet_session_vm.cpp");
    const std::string rs   = slurp(srcRoot + "/src/amd/garnet_ring_gfx.cpp");
    const std::string rc   = slurp(srcRoot + "/src/amd/garnet_ring_compute.cpp");
    const std::string hr   = slurp(srcRoot + "/src/amd/garnet_hang_recovery.cpp");
    const std::string drv  = slurp(srcRoot + "/src/GarnetDriverDiag.cpp");
    const std::string uc   = slurp(srcRoot + "/src/GarnetUserClient.cpp");
    const std::string ct   = slurp(srcRoot + "/src/amd/compute_test.cpp");
    const std::string sdma = slurp(srcRoot + "/src/amd/sdma_v7_0.cpp");
    const std::string cp   = slurp(srcRoot + "/src/amd/cp_v12_0.cpp");
    const std::string mes  = slurp(srcRoot + "/src/amd/mes_v12_1.cpp");
    const std::string init = slurp(srcRoot + "/src/amd/amdgpu_init.cpp");

    check(s1b.find("ScopedGfxOffGuard") != std::string::npos, "native_s1b.cpp uses ScopedGfxOffGuard");
    check(vm.find("ScopedGfxOffGuard") != std::string::npos, "garnet_session_vm.cpp uses ScopedGfxOffGuard");
    check(rs.find("ScopedGfxOffGuard") != std::string::npos, "garnet_ring_gfx.cpp uses ScopedGfxOffGuard");
    check(rc.find("ScopedGfxOffGuard") != std::string::npos, "garnet_ring_compute.cpp uses ScopedGfxOffGuard");
    check(hr.find("ScopedGfxOffGuard") != std::string::npos, "garnet_hang_recovery.cpp uses ScopedGfxOffGuard");
    check(hr.find("cp_ring_test(dev, cp, 500000ull, /*callerHoldsGfxOff=*/true)") != std::string::npos,
          "garnet_hang_recovery.cpp passes callerHoldsGfxOff=true to cp_ring_test under gRingLock");
    check(drv.find("ScopedGfxOffGuard") != std::string::npos, "GarnetDriverDiag.cpp uses ScopedGfxOffGuard");
    check(uc.find("ScopedGfxOffGuard") != std::string::npos, "GarnetUserClient.cpp uses ScopedGfxOffGuard");
    check(ct.find("ScopedGfxOffGuard") != std::string::npos, "compute_test.cpp uses ScopedGfxOffGuard");
    check(sdma.find("sdma_use_bar2_doorbell_only") != std::string::npos, "sdma_v7_0.cpp uses BAR2-only doorbell policy");
    check(sdma.find("dev.gfxoffHwAwakeForTeardown()") != std::string::npos,
          "sdma_v7_0.cpp gates sdma_quiesce_for_teardown on gfxoffHwAwakeForTeardown");
    check(cp.find("cp_ring_test(const DeviceContext &dev, CPContext &cp, uint64_t timeout_us,\n                           bool callerHoldsGfxOff)") != std::string::npos &&
          cp.find("dev.gfxoffHwAwakeForTeardown()") != std::string::npos,
          "cp_v12_0.cpp guards cp_ring_test and teardown CP MMIO");
    check(mes.find("teardownOwnsGfxOff") != std::string::npos &&
          mes.find("dev.gfxoffHwAwakeForTeardown()") != std::string::npos,
          "mes_v12_1.cpp supports post-quarantine teardownOwnsGfxOff with gfxoffHwAwakeForTeardown");
    check(init.find("gc_teardown_mmio_allowed") != std::string::npos &&
          init.find("/*teardownOwnsGfxOff=*/true") != std::string::npos,
          "amdgpu_init.cpp gates GC teardown MMIO and passes teardownOwnsGfxOff=true to MES");
}

static void test_teardown_mmio_gates() {
    using namespace rdna4gfxoff;
    check(teardown_already_awake_on_shutdown(true, false, true),
          "clean S5 Shutdown with confirmed awake GC permits teardown success");
    check(!teardown_already_awake_on_shutdown(false, false, true),
          "unverified S3 wake (shutdownSeen=false) fails closed");
    check(!teardown_already_awake_on_shutdown(true, true, true),
          "faulted S5 Shutdown fails closed");
    check(!teardown_already_awake_on_shutdown(true, false, false),
          "asleep GC during S5 Shutdown fails closed");

    check(gc_teardown_mmio_allowed(false, true, true),
          "GC teardown MMIO allowed only when unfaulted, teardownOk, and hwAwakeForTeardown");
    check(!gc_teardown_mmio_allowed(true, true, true),
          "smuFaulted blocks GC teardown MMIO");
    check(!gc_teardown_mmio_allowed(false, false, true),
          "failed gfx_off_teardown blocks GC teardown MMIO");
    check(!gc_teardown_mmio_allowed(false, true, false),
          "unverified/asleep GC blocks GC teardown MMIO");
}

static void test_scoped_umq_control_plane_cycle() {
    using namespace rdna4gfxoff;
    GuardState g;
    g.configure(true, 1u, /*hysteresis=*/true);
    check(g.arm_while_awake(), "arm GFXOFF for scoped UMQ control-plane lifecycle");

    // 1. Initial idle period allows GFXOFF sleep (simulating post-boot quiet window).
    g.pending_allow  = true;
    g.allow_deadline = 1000000000ull;
    volatile uint64_t fastState = kGfxOffFastOpenBit;
    check(gfxoff_fast_try_close_for_allow(&fastState), "quiet fast-state closes for AllowGfxOff");
    Action a = g.on_idle_timer(true, 1000000000ull);
    check(a == Action::SendAllow, "initial idle window issues SendAllow");
    g.commit(a, true);
    check(!g.hw_disallowed && !g.fast_path_allowed(false, false, false),
          "GC asleep in GFXOFF disables fast path until woken");

    // 2. Scoped UMQ createQueue control-plane RPC wakes GC via SendDisallow, then releases
    //    back to disallow_count==0 and arms 1000 ms idle timer (no lifetime hold).
    a = g.request(false, true);
    check(a == Action::SendDisallow, "UMQ createQueue wakes asleep GC via SendDisallow");
    g.commit(a, true);
    gfxoff_fast_set_open(&fastState, true);
    check(g.hw_disallowed && g.disallow_count == 1u && g.fast_path_allowed(false, false, false),
          "UMQ createQueue RPC holds GC awake and re-opens fast path");

    a = g.request(true, true);
    check(a == Action::ScheduleAllow && g.disallow_count == 0u && g.pending_allow,
          "UMQ createQueue release drops refcount to 0 and schedules idle AllowGfxOff");
    g.allow_deadline = 3000000000ull;

    // 3. Subsequent quiet idle timer closes fast state and re-enters GFXOFF while UMQ stays mapped.
    check(gfxoff_fast_try_close_for_allow(&fastState), "quiet mapped UMQ closes fast state cleanly");
    a = g.on_idle_timer(true, 3000000000ull);
    check(a == Action::SendAllow, "quiet mapped UMQ enters GFXOFF via SendAllow");
    g.commit(a, true);
    check(!g.hw_disallowed && g.allow_ops == 2u && g.disallow_ops == 1u &&
          g.disallow_count == 0u && g.underflow_count == 0u,
          "mapped idle UMQ achieves balanced AllowGfxOff entry with zero refcount leaks or underflows");
}

int main(int argc, char **argv) {
    test_boot_policy();
    test_hysteresis_and_coalescing();
    test_underflow_and_fault_latch();
    test_unconfirmed_power_transition();
    test_slow_allow_circuit_breaker();
    test_nested_raii_error_unwind_and_nonblocking();
    test_guard_needed_fast_bypass_predicate();
    test_teardown_mmio_gates();
    test_scoped_umq_control_plane_cycle();
    if (argc >= 2) test_production_pins(argv[1]);
    std::printf("garnet_gfxoff_guard_test: %d/%d checks passed, %d failed\n", gRun - gFail, gRun, gFail);
    return gFail ? 1 : 0;
}
