// garnet_gfxoff_pure.h: refcounted GC MMIO GFXOFF guard state machine,
// 1000 ms delayed-idle AllowGfxOff hysteresis, and SDMA7 zero-MMIO doorbell policy.
//
// Boot-arg policy (`garnet-gfxoff`):
//   absent          -> guarded hardware AllowGfxOff remains OFF (explicit opt-in required)
//   garnet-gfxoff=0 -> explicit emergency kill-switch: forces GFXOFF off and blocks arming
//   garnet-gfxoff=1 -> explicit hardware AllowGfxOff protected by balanced Disallow/Allow refcount
//
// Safety invariants:
//   - Nested disallow calls increment refcount without spamming SMU mailbox (only 0 -> 1 sends DisallowGfxOff).
//   - 1 -> 0 release debounces via ~1000 ms idle timer (ScheduleAllow) so interactive drags and rapid
//     VM flushes coalesce without synchronous SMU mailbox churn; a subsequent 0 -> 1 acquire before
//     the timer fires cancels pending_allow with zero SMU traffic.
//   - Unmatched allow at refcount 0 returns Underflow, never wraps, never sends AllowGfxOff.
//   - If DisallowGfxOff fails or SMU is offline while GFXOFF is active, latches faulted (fail-safe)
//     so callers fail closed instead of touching powered-down GC MMIO, and never silently re-allow.
#pragma once

#include <stdint.h>

namespace rdna4gfxoff {

constexpr uint32_t kGfxOffIdleDelayMs  = 1000u;     // matches idle-dpm quiet window; avoids drag-time SMU churn
constexpr uint64_t kGfxOffLateThreshUs = 500000ull; // 500 ms single AllowGfxOff SMU reply threshold
constexpr uint32_t kGfxOffLateMax      = 3u;        // 3 slow AllowGfxOff replies disable GFXOFF for this boot

// Lock-free awake fast-path state word layout (DeviceContext::gfxoffFastState):
//   bit 63     : FAST_OPEN — GC confirmed awake and not entering AllowGfxOff/sleep/quarantine
//   bit 62     : ACTIVITY  — at least one fast-path guard acquired since last idle-timer check
//   bits [31:0]: active fast-path ScopedGfxOffGuard count (in-flight MMIO/submit readers)
constexpr uint64_t kGfxOffFastOpenBit     = 1ull << 63;
constexpr uint64_t kGfxOffFastActivityBit = 1ull << 62;
constexpr uint64_t kGfxOffFastCountMask   = 0x00000000FFFFFFFFull;
constexpr uint32_t kGfxOffFastCountMax    = 0xFFFFFFFEu;

inline bool gfxoff_fast_try_acquire(volatile uint64_t *state, bool markActivity = true) {
    if (!state) return false;
    uint64_t cur = __atomic_load_n(state, __ATOMIC_ACQUIRE);
    while ((cur & kGfxOffFastOpenBit) != 0ull &&
           (cur & kGfxOffFastCountMask) < kGfxOffFastCountMax) {
        const uint64_t next = (cur + 1ull) | (markActivity ? kGfxOffFastActivityBit : 0ull);
        if (__atomic_compare_exchange_n(state, &cur, next, /*weak=*/true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

inline void gfxoff_fast_release(volatile uint64_t *state) {
    if (!state) return;
    (void)__atomic_fetch_sub(state, 1ull, __ATOMIC_ACQ_REL);
}

inline void gfxoff_fast_set_open(volatile uint64_t *state, bool open) {
    if (!state) return;
    if (open) {
        (void)__atomic_fetch_or(state, kGfxOffFastOpenBit, __ATOMIC_RELEASE);
    } else {
        (void)__atomic_fetch_and(state, ~kGfxOffFastOpenBit, __ATOMIC_SEQ_CST);
    }
}

// Atomically clears ACTIVITY and reports whether any fast-path reader is active or ran recently.
inline bool gfxoff_fast_consume_activity_or_busy(volatile uint64_t *state) {
    if (!state) return false;
    const uint64_t prev = __atomic_fetch_and(state, ~kGfxOffFastActivityBit, __ATOMIC_ACQ_REL);
    return (prev & (kGfxOffFastCountMask | kGfxOffFastActivityBit)) != 0ull;
}

// Atomically closes FAST_OPEN and clears ACTIVITY before sending AllowGfxOff.
// Returns true iff zero fast-path readers were active and no fast-path activity occurred;
// otherwise the caller must abort AllowGfxOff and re-open FAST_OPEN via sync under SmuSeq.
inline bool gfxoff_fast_try_close_for_allow(volatile uint64_t *state) {
    if (!state) return true;
    const uint64_t prev = __atomic_fetch_and(
        state, ~(kGfxOffFastOpenBit | kGfxOffFastActivityBit), __ATOMIC_ACQ_REL);
    return (prev & (kGfxOffFastCountMask | kGfxOffFastActivityBit)) == 0ull;
}

inline bool gfxoff_kill_switch_active(bool present, uint32_t value) {
    return present && value == 0u;
}

// Guarded GFXOFF is opt-in (aligned with rdna4pwr::gfxoff_opt_in).
inline bool gfxoff_hw_opt_in(bool present, uint32_t value) {
    return present && value == 1u;
}

// Pure SDMA7 doorbell policy: when BAR2 covers [offs, offs + 8), sysmem wptr +
// NBIO HDP flush + BAR2 WDOORBELL64 wake GFXOFF in hardware with zero GC MMIO
// and zero SMU lock dependency under gScanoutLock.
inline bool sdma_use_bar2_doorbell_only(bool bar2Mapped, uint64_t offs, uint64_t bar2Size) {
    return bar2Mapped && offs <= bar2Size && (bar2Size - offs) >= 8ull;
}

// Clean S5 Shutdown already sent DisallowGfxOff before setting wakeUnverified;
// allow gfx_off_teardown() to report success iff GC was confirmed awake and unfaulted.
inline bool teardown_already_awake_on_shutdown(bool shutdownSeen, bool faulted, bool hwDisallowed) {
    return shutdownSeen && !faulted && hwDisallowed;
}

// Fail-closed gate for post-quarantine GC MMIO teardown (RLC CG, SDMA, MES, CP)
// inside bringup_hw_suspend() after gfx_off_teardown().
inline bool gc_teardown_mmio_allowed(bool smuFaulted, bool teardownOk, bool hwAwakeForTeardown) {
    return !smuFaulted && teardownOk && hwAwakeForTeardown;
}

enum class Action : uint8_t {
    None          = 0, // No SMU mailbox or timer action needed.
    SendDisallow  = 1, // 0 -> 1 while hw_disallowed == false: send PPSMC::DisallowGfxOff and commit().
    SendAllow     = 2, // Synchronous or timer-fired allow: send PPSMC::AllowGfxOff and commit().
    Underflow     = 3, // allow() called with refcount == 0: refused, no SMU traffic.
    Faulted       = 4, // Disallow failed or SMU offline while GFXOFF active: fail closed.
    ScheduleAllow = 5, // 1 -> 0 with hysteresis enabled: arm delayed-idle AllowGfxOff timer.
};

struct GuardState {
    bool     hw_enabled         { false }; // opt-in with a working guard and idle timer
    bool     kill_switch        { false }; // true when garnet-gfxoff=0 explicitly specified
    bool     opt_in_off         { false }; // true when garnet-gfxoff absent or non-1 (default OFF)
    bool     hw_disallowed      { true };  // false also covers an unknown result from AllowGfxOff
    bool     faulted            { false }; // sticky fail-safe latch on DisallowGfxOff / SMU-not-ready failure
    bool     late_disabled      { false }; // sticky boot-lifetime latch after kGfxOffLateMax slow AllowGfxOff replies
    bool     hysteresis_enabled { true };  // true: 1 -> 0 schedules delayed AllowGfxOff
    bool     pending_allow      { false }; // true while delayed AllowGfxOff timer is armed
    uint64_t allow_deadline     { 0u };
    uint32_t disallow_count     { 0u };    // active nested disallow depth
    uint32_t disallow_ops       { 0u };    // successful hw_disallowed=false -> true DisallowGfxOff transitions
    uint32_t allow_ops          { 0u };    // successful AllowGfxOff transitions
    uint32_t idle_timer_arms    { 0u };    // 1 -> 0 transitions that armed the delayed-idle timer
    uint32_t idle_timer_cancels { 0u };    // 0 -> 1 transitions coalesced while timer was pending
    uint32_t underflow_count    { 0u };    // refused unmatched allow() calls
    uint32_t fault_count        { 0u };    // DisallowGfxOff / SMU-not-ready failure count
    uint32_t late_allow_count   { 0u };    // AllowGfxOff replies slower than kGfxOffLateThreshUs (500 ms)
    uint64_t max_allow_us       { 0u };    // slowest observed AllowGfxOff SMU reply in microseconds

    void configure(bool bootArgPresent, uint32_t bootArgValue, bool hysteresis = true) {
        kill_switch        = gfxoff_kill_switch_active(bootArgPresent, bootArgValue);
        opt_in_off         = !kill_switch && !gfxoff_hw_opt_in(bootArgPresent, bootArgValue);
        hw_enabled         = false;
        hw_disallowed      = true;
        faulted            = false;
        late_disabled      = false;
        hysteresis_enabled = hysteresis;
        pending_allow      = false;
        allow_deadline     = 0u;
        disallow_count     = 0u;
        disallow_ops       = 0u;
        allow_ops          = 0u;
        idle_timer_arms    = 0u;
        idle_timer_cancels = 0u;
        underflow_count    = 0u;
        fault_count        = 0u;
        late_allow_count   = 0u;
        max_allow_us       = 0u;
    }

    const char *disabled_reason() const {
        if (late_disabled) return "late-allow-breaker";
        if (faulted)       return "disallow-fault";
        if (kill_switch)   return "kill-switch";
        if (opt_in_off)    return "opt-in-off";
        if (!hw_enabled)   return "blocked";
        return "none";
    }

    // True when ScopedGfxOffGuard must inspect GFXOFF state instead of bypassing
    // unconditionally. When GFXOFF is inactive (!hw_enabled) and GC is already
    // awake (hw_disallowed), returns false even while persistent holders such as
    // UMQs keep disallow_count > 0.
    bool guard_needed(bool sleepPending, bool wakeUnverified, bool powerQuarantined) const {
        return (hw_enabled && !late_disabled) ||
               !hw_disallowed ||
               pending_allow ||
               faulted ||
               sleepPending ||
               wakeUnverified ||
               powerQuarantined;
    }

    // True when GC is confirmed awake and ScopedGfxOffGuard may use the lock-free
    // atomic fast path without acquiring SmuSeq (including when hw_enabled is true
    // with delayed-idle hysteresis).
    bool fast_path_allowed(bool sleepPending, bool wakeUnverified, bool powerQuarantined) const {
        return hw_disallowed &&
               !faulted &&
               !sleepPending &&
               !wakeUnverified &&
               !powerQuarantined &&
               (!hw_enabled || late_disabled || hysteresis_enabled);
    }

    bool arm_while_awake() {
        if (!hw_disallowed || kill_switch || faulted || late_disabled) return false;
        hw_enabled = true;
        return true;
    }

    // Records elapsed AllowGfxOff SMU reply latency. Returns Action::SendDisallow
    // on the kGfxOffLateMax-th slow reply so the caller disallows GFXOFF for this boot.
    Action note_allow_latency_us(uint64_t elapsedUs) {
        if (elapsedUs > max_allow_us) max_allow_us = elapsedUs;
        if (elapsedUs <= kGfxOffLateThreshUs) return Action::None;
        if (late_allow_count != UINT32_MAX) late_allow_count++;
        if (late_disabled || late_allow_count < kGfxOffLateMax) return Action::None;
        late_disabled = true;
        return disable_hw();
    }

    // Teardown / permanent disable for remainder of boot.
    // Clears any pending delayed allow and returns SendDisallow if hardware currently allows GFXOFF.
    Action disable_hw() {
        hw_enabled    = false;
        pending_allow = false;
        return hw_disallowed ? Action::None : Action::SendDisallow;
    }

    void finish_disable(bool smuOk) {
        hw_disallowed = smuOk;
        if (!smuOk) {
            faulted = true;
            fault_count++;
        }
    }

    // Request GFXOFF disallowed (allow == false) or re-allowed (allow == true).
    // When SendDisallow, SendAllow, or ScheduleAllow is returned:
    //   - SendDisallow / SendAllow: caller MUST invoke commit(action, smuOk).
    //   - ScheduleAllow: caller arms the ~1000 ms idle timer to later run on_idle_timer().
    Action request(bool allow, bool smuReady) {
        if (!allow) {
            if (faulted) {
                fault_count++;
                return Action::Faulted;
            }
            if (disallow_count > 0u) {
                if (disallow_count != UINT32_MAX) disallow_count++;
                return Action::None;
            }
            if (hw_disallowed) {
                // GC is already kept awake (e.g. pending_allow hysteresis window): cancel pending allow
                // and take the guard with zero SMU mailbox traffic.
                if (pending_allow) {
                    pending_allow = false;
                    idle_timer_cancels++;
                }
                disallow_count = 1u;
                return Action::None;
            }
            if (!smuReady) {
                faulted = true;
                fault_count++;
                return Action::Faulted;
            }
            return Action::SendDisallow;
        }

        // allow == true
        if (disallow_count == 0u) {
            underflow_count++;
            return Action::Underflow;
        }
        disallow_count--;
        if (kill_switch || !hw_enabled || faulted || late_disabled) return Action::None;
        if (disallow_count == 0u && hw_disallowed) {
            if (!smuReady) {
                // Fail-safe: stay disallowed rather than pretending AllowGfxOff succeeded.
                return Action::None;
            }
            if (hysteresis_enabled) {
                pending_allow = true;
                idle_timer_arms++;
                return Action::ScheduleAllow;
            }
            return Action::SendAllow;
        }
        return Action::None;
    }

    // Non-blocking acquire for interrupt/leaf contexts that cannot issue blocking SMU RPCs:
    //   - Action::None:         GC is already awake; disallow_count was incremented safely.
    //   - Action::SendDisallow: GC may be asleep in GFXOFF; state unchanged, caller must defer.
    //   - Action::Faulted:      GFXOFF guard is faulted; caller must fail closed.
    Action try_acquire_nonblocking() {
        if (faulted) {
            return Action::Faulted;
        }
        if (disallow_count > 0u) {
            if (disallow_count != UINT32_MAX) disallow_count++;
            return Action::None;
        }
        if (hw_disallowed) {
            if (pending_allow) {
                pending_allow = false;
                idle_timer_cancels++;
            }
            disallow_count = 1u;
            return Action::None;
        }
        return Action::SendDisallow;
    }

    // An invocation already waiting on the SMU lock can outlive its scheduled epoch.
    Action on_idle_timer(bool smuReady, uint64_t now) {
        if (kill_switch || !hw_enabled || faulted || late_disabled || !pending_allow) {
            pending_allow = false;
            return Action::None;
        }
        if (now < allow_deadline) return Action::None;
        if (disallow_count > 0u || !hw_disallowed || !smuReady) {
            pending_allow = false;
            return Action::None;
        }
        pending_allow = false;
        return Action::SendAllow;
    }

    // Remaining milliseconds (> 0) to re-arm the idle timer when on_idle_timer()
    // returned Action::None because allow_deadline moved into the future (for
    // example from a nested guard inside a timer callback). Returns 0 otherwise.
    uint32_t pending_allow_rearm_ms(bool smuReady, uint64_t now) const {
        if (kill_switch || !hw_enabled || faulted || late_disabled ||
            !pending_allow || disallow_count > 0u || !hw_disallowed || !smuReady) {
            return 0u;
        }
        if (now >= allow_deadline) return 0u;
        const uint64_t maxRemNs = static_cast<uint64_t>(kGfxOffIdleDelayMs) * 1000000ull;
        const uint64_t remNs = allow_deadline - now;
        if (remNs >= maxRemNs) return kGfxOffIdleDelayMs;
        const uint32_t remMs = static_cast<uint32_t>((remNs + 999999ull) / 1000000ull);
        return (remMs != 0u) ? remMs : 1u;
    }

    void commit(Action action, bool smuOk) {
        if (action == Action::SendDisallow) {
            if (smuOk) {
                hw_disallowed = true;
                pending_allow = false;
                if (disallow_count != UINT32_MAX) disallow_count++;
                disallow_ops++;
            } else {
                // Fail-safe: latch faulted and do NOT increment disallow_count so
                // the caller knows the acquire failed and skips matching release.
                faulted = true;
                pending_allow = false;
                fault_count++;
            }
        } else if (action == Action::SendAllow) {
            hw_disallowed = false;
            pending_allow = false;
            if (smuOk) {
                allow_ops++;
            }
        }
    }
};

} // namespace rdna4gfxoff
