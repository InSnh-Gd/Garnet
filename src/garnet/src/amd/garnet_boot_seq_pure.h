#pragma once
#include <stdint.h>
#include "garnet_boot_default_pure.h"
#include "garnet_boot_watchdog_pure.h"
#include "native_agdc_pure.h"

namespace garnetboot {

enum class ProbeVerdict : uint8_t {
    Admit = 0,
    KillSwitch,
    UnsupportedPci,
    KickerSilicon,
    FirmwareIncomplete,
    WatchdogParked,
};

struct ProbeGateIn {
    bool garnetArgPresent;
    uint32_t garnetArgValue;
    bool asicSupported;
    bool isKicker;
    bool fwComplete;
    bool watchdogBypass;
    bool watchdogArmedThisBoot;
    uint32_t watchdogCount;
};

// Shared fail-closed probe gate for GarnetDriver and AMDGarnetPrimaryFramebuffer.
constexpr ProbeVerdict probe_gate(const ProbeGateIn &in) {
    if (!on_unless_zero(in.garnetArgPresent, in.garnetArgValue)) return ProbeVerdict::KillSwitch;
    if (!in.asicSupported) return ProbeVerdict::UnsupportedPci;
    if (in.isKicker) return ProbeVerdict::KickerSilicon;
    if (!in.fwComplete) return ProbeVerdict::FirmwareIncomplete;
    if (!in.watchdogArmedThisBoot) {
        const WatchdogDecisionResult wd = garnet_watchdog_decide(true, in.watchdogBypass, in.watchdogCount);
        if (wd.decision == kWatchdogPark) return ProbeVerdict::WatchdogParked;
    }
    return ProbeVerdict::Admit;
}

constexpr int32_t kConsoleProbeScoreBoost = 5000;

constexpr int32_t probe_score_for_console(int32_t baseScore, bool ownsConsole) {
    if (!ownsConsole) return baseScore;
    return baseScore <= (INT32_MAX - kConsoleProbeScoreBoost)
               ? (baseScore + kConsoleProbeScoreBoost)
               : INT32_MAX;
}

constexpr bool display_boot_enabled(bool dispLatchedOn, bool hasConsoleFb) {
    return dispLatchedOn && hasConsoleFb;
}

// Explicit pre-boot M6 override (`garnet-m6=1`); decoupled from default-ON
// `garnet-dual-display` so stale pre-boot DisplayNub checks stay intact.
constexpr bool m6_preboot_override(bool m6Present, uint32_t m6Val) {
    return m6Present && m6Val == 1u;
}

enum class State : uint8_t {
    Idle = 0,
    Holding,
    Linking,
    Armed,
    ReadyHeadless,
    Skipped,
    Failed,
};

enum class Reason : uint8_t {
    None = 0,
    MetalOff,
    StageOff,
    S1b,
    Hung,
    AuxOff,
    DispNub,
    NoFramebuffer,
    NoWrangler,
    Agdc,
    AccelTimeout,
    Adopt,
    Arm,
    HoldTimeout,
    Stopped,
};

struct Pre {
    bool metalOn;
    bool stageFull;
    bool s1bOk;
    bool hung;
    bool auxOn;
    bool dispNub;
    bool m6;
};

// Evaluation order: metal, stage, s1b, hung, aux, dispNub && !m6.
constexpr Reason precheck(const Pre &p) {
    if (!p.metalOn) return Reason::MetalOff;
    if (!p.stageFull) return Reason::StageOff;
    if (!p.s1bOk) return Reason::S1b;
    if (p.hung) return Reason::Hung;
    if (!p.auxOn) return Reason::AuxOff;
    if (p.dispNub && !p.m6) return Reason::DispNub;
    return Reason::None;
}

// Outer safety ceiling on GarnetDriver::adjustBusy(+1) so a missing external
// dependency can never stall macOS boot indefinitely. Individual stages wait
// event-driven (IOKit matching notifications / condition wakeups) with bounded
// dead-letter rematch nudges. BootKC MUST stay strictly under XNU's 60 s
// IOKitWaitQuiet busy-timeout and the 60 s desktop recovery watchdog; late
// GarnetAccel arrival still promotes via link_admits_late() after release.
constexpr uint32_t kHoldCapMs            = 15000u;
constexpr uint32_t kBootKcHoldCapMs      = 45000u;
constexpr uint32_t kBootKcMatchBudgetMs  = 20000u;

constexpr uint32_t hold_cap_ms(bool bootKcLateBind) {
    return bootKcLateBind ? kBootKcHoldCapMs : kHoldCapMs;
}

// Compute the remaining hold-cap budget without ever extending total
// adjustBusy(+1) duration past capMs (keeping BootKC strictly < 60 s).
constexpr uint32_t rearm_match_timeout_ms(uint64_t elapsedMs,
                                          uint32_t capMs,
                                          uint32_t desiredMinMs) {
    (void)desiredMinMs;
    if (elapsedMs >= static_cast<uint64_t>(capMs)) return 0u;
    return static_cast<uint32_t>(static_cast<uint64_t>(capMs) - elapsedMs);
}

// Exponential backoff (500 -> 1000 -> 2000 -> 4000 ms) for dead-letter
// IOPCIDevice rematch nudges when an async matching event is coalesced/dropped.
constexpr uint32_t rematch_backoff_ms(uint32_t attempt) {
    if (attempt == 0u) return 500u;
    if (attempt == 1u) return 1000u;
    if (attempt == 2u) return 2000u;
    return 4000u;
}

// AGDC publish statuses that can clear while demand-loaded kexts (AppleGraphicsDeviceControl,
// IOAcceleratorFamily2) or peer services finish registering; fatal layout/ABI/start errors fail immediately.
constexpr bool agdc_status_transient(uint32_t st) {
    return st == rdna4agdc::kNoAgdc ||
           st == rdna4agdc::kNoFamily ||
           st == rdna4agdc::kNoFbPci ||
           st == rdna4agdc::kNoWrangler ||
           st == rdna4agdc::kHeld;
}

// Bounded retry backoff (50 -> 100 -> 200 -> 250 ms) while AGDC / IOAcceleratorFamily2
// metaclasses finish registering under the outer hold-cap ceiling.
constexpr uint32_t agdc_retry_delay_ms(uint32_t attempt) {
    if (attempt == 0u) return 50u;
    if (attempt == 1u) return 100u;
    if (attempt == 2u) return 200u;
    return 250u;
}

constexpr bool link_admits(State s, bool holdHeld) {
    return s == State::Linking && holdHeld;
}

// Late GarnetAccel arrival is admitted after a hold-cap timeout provided the
// offer stayed open and neither shutdown nor GPU hang occurred.
constexpr bool link_admits_late(State s, bool holdHeld, bool lateLinkOpen,
                                bool cancelReq, bool hung) {
    if (cancelReq || hung) return false;
    if (link_admits(s, holdHeld)) return true;
    return lateLinkOpen && s == State::Failed;
}

// Secondary display bringup runs whenever the primary framebuffer is up and
// the GPU is neither stopping nor hung, even if GarnetAccel timed out or was disabled.
constexpr bool should_bringup_secondary(bool dispOn, bool primaryFbReady,
                                        bool cancelReq, bool hung,
                                        State finalState, Reason finalReason) {
    if (!dispOn || !primaryFbReady || cancelReq || hung) return false;
    if (finalState == State::Armed) return true;
    if (finalReason == Reason::Stopped || finalReason == Reason::Hung ||
        finalReason == Reason::NoFramebuffer) {
        return false;
    }
    return true;
}

constexpr State terminal_ready_state(bool dispOn) {
    return dispOn ? State::Armed : State::ReadyHeadless;
}

// Overflow-safe check for whether a bounded wait step still fits inside capMs.
constexpr bool step_fits_cap(uint64_t elapsedMs, uint32_t stepMs, uint32_t capMs) {
    return elapsedMs <= static_cast<uint64_t>(capMs) &&
           static_cast<uint64_t>(stepMs) <= static_cast<uint64_t>(capMs) - elapsedMs;
}

constexpr bool step_fits(uint64_t elapsedMs, uint32_t stepMs) {
    return step_fits_cap(elapsedMs, stepMs, kHoldCapMs);
}

constexpr const char *state_token(State s) {
    switch (s) {
    case State::Idle:          return "IDLE";
    case State::Holding:       return "HOLDING";
    case State::Linking:       return "LINKING";
    case State::Armed:         return "ARMED";
    case State::ReadyHeadless: return "READY_HEADLESS";
    case State::Skipped:       return "SKIPPED";
    case State::Failed:        return "FAILED";
    }
    return "UNKNOWN";
}

constexpr const char *reason_token(Reason r) {
    switch (r) {
    case Reason::None:          return "none";
    case Reason::MetalOff:      return "metal";
    case Reason::StageOff:      return "stage";
    case Reason::S1b:           return "s1b";
    case Reason::Hung:          return "hung";
    case Reason::AuxOff:        return "aux";
    case Reason::DispNub:       return "dispnub";
    case Reason::NoFramebuffer: return "framebuffer";
    case Reason::NoWrangler:    return "wrangler";
    case Reason::Agdc:          return "agdc";
    case Reason::AccelTimeout:  return "accel";
    case Reason::Adopt:         return "adopt";
    case Reason::Arm:           return "arm";
    case Reason::HoldTimeout:   return "hold-timeout";
    case Reason::Stopped:       return "stopped";
    }
    return "unknown";
}

// Atomic 1 -> 0 CAS; the single gate protecting adjustBusy(-1).
inline bool release_once(uint32_t *held) {
    if (!held) return false;
    uint32_t expected = 1u;
    return __atomic_compare_exchange_n(held, &expected, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

} // namespace garnetboot
