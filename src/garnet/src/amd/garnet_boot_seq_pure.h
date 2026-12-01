#pragma once
#include <stdint.h>

namespace garnetboot {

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

constexpr uint32_t kHoldCapMs       = 15000u;
constexpr uint32_t kFbWaitMs        = 5000u;
constexpr uint32_t kWranglerWaitMs  = 3000u;
constexpr uint32_t kAccelWaitMs     = 2000u;
constexpr uint32_t kAccelLoadWaitMs = 3000u;

constexpr bool link_admits(State s, bool holdHeld) {
    return s == State::Linking && holdHeld;
}

// Overflow-safe check against the 15 s hold cap.
constexpr bool step_fits(uint64_t elapsedMs, uint32_t stepMs) {
    return elapsedMs <= static_cast<uint64_t>(kHoldCapMs) &&
           static_cast<uint64_t>(stepMs) <= static_cast<uint64_t>(kHoldCapMs) - elapsedMs;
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
