#pragma once

#include <stddef.h>
#include <stdint.h>

namespace garnet_baco {

// SMU 14.0.2/14.0.3 PowerPlay PlatformCaps bits (smu_v14_0_2_pptable.h).
constexpr uint32_t kPpPlatformCapBaco    = 0x00000008u;
constexpr uint32_t kPpPlatformCapMaco    = 0x00000010u;

// Companion PCI Function 1 HDMI/DP audio device identity and PMCSR state bits.
constexpr uint16_t kAmdVendorId          = 0x1002u;
constexpr uint16_t kRdna4HdaDeviceId     = 0xAB40u;
constexpr uint16_t kPciPmcsrStateMask    = 0x0003u;
constexpr uint16_t kPciPmStateD0         = 0x0000u;
constexpr uint16_t kPciPmStateD3Hot      = 0x0003u;

constexpr uint64_t kDefaultIdleThresholdMs = 5000ull;

constexpr bool runpm_boot_enabled(bool present, uint32_t value) {
    return present && value == 1u;
}

enum class RunPmMode : uint8_t {
    Disabled = 0,
    Unsupported = 1,
    Baco = 2,
    Bamaco = 3,
};

constexpr const char *runpm_mode_name(RunPmMode m) {
    switch (m) {
    case RunPmMode::Disabled:    return "disabled";
    case RunPmMode::Unsupported: return "unsupported";
    case RunPmMode::Baco:        return "BACO";
    case RunPmMode::Bamaco:      return "BAMACO";
    }
    return "unknown";
}

// Prefer BAMACO (VRAM self-refresh, zero host eviction) when both BACO and MACO
// circuitry bits are set; fall back to BACO; MACO without BACO fails closed.
constexpr RunPmMode select_runpm_mode(bool runpmOptIn, uint32_t ppPlatformCaps) {
    if (!runpmOptIn) return RunPmMode::Disabled;
    if ((ppPlatformCaps & kPpPlatformCapBaco) == 0u) return RunPmMode::Unsupported;
    if ((ppPlatformCaps & kPpPlatformCapMaco) != 0u) return RunPmMode::Bamaco;
    return RunPmMode::Baco;
}

constexpr bool mode_requires_vram_eviction(RunPmMode m) {
    return m == RunPmMode::Baco;
}

// ---- Companion Function 1 HDA Audio (1002:AB40) D3 Interlock ---------------

enum class AudioFuncState : uint8_t {
    Absent = 0,
    PresentD3Hot = 1,
    PresentAwake = 2,
    ConfigUnreadable = 3,
};

constexpr AudioFuncState classify_audio_func(bool present,
                                             uint16_t vendorId,
                                             uint16_t deviceId,
                                             bool pmCapFound,
                                             uint16_t pmcsr) {
    if (!present) return AudioFuncState::Absent;
    if (vendorId == 0xFFFFu || deviceId == 0xFFFFu || !pmCapFound || pmcsr == 0xFFFFu) {
        return AudioFuncState::ConfigUnreadable;
    }
    if ((pmcsr & kPciPmcsrStateMask) == kPciPmStateD3Hot) {
        return AudioFuncState::PresentD3Hot;
    }
    return AudioFuncState::PresentAwake;
}

constexpr bool audio_allows_d3(AudioFuncState st) {
    return st == AudioFuncState::Absent || st == AudioFuncState::PresentD3Hot;
}

// ---- Four-Way Runtime D3hot / BAMACO / BACO Entry Gate ---------------------

constexpr uint32_t kBlockNone            = 0u;
constexpr uint32_t kBlockRunPmDisabled   = 1u << 0;
constexpr uint32_t kBlockModeUnsupported = 1u << 1;
constexpr uint32_t kBlockActiveDisplay   = 1u << 2;
constexpr uint32_t kBlockLiveBar0Mmap    = 1u << 3;
constexpr uint32_t kBlockBusyWork        = 1u << 4;
constexpr uint32_t kBlockAudioNotD3      = 1u << 5;
constexpr uint32_t kBlockIdleNotElapsed  = 1u << 6;
constexpr uint32_t kBlockQuarantined     = 1u << 7;

struct EntryGateInput {
    bool           runpmOptIn            { false };
    uint32_t       ppPlatformCaps        { 0u };
    uint32_t       activeDisplayCount    { 0u };
    uint32_t       liveUserBar0MmapCount { 0u };
    uint32_t       inFlightSubmits       { 0u };
    uint32_t       pendingWorkCount      { 0u };
    AudioFuncState audioState            { AudioFuncState::Absent };
    uint64_t       idleElapsedMs         { 0ull };
    uint64_t       idleThresholdMs       { kDefaultIdleThresholdMs };
    bool           quarantined           { false };
};

struct EntryGateResult {
    bool      allowed      { false };
    RunPmMode selectedMode { RunPmMode::Disabled };
    uint32_t  blockerMask  { kBlockNone };
};

// Evaluates every entry invariant independently so diagnostics report all
// simultaneous blockers rather than short-circuiting on the first failure.
constexpr EntryGateResult eval_entry_gate(const EntryGateInput &in) {
    EntryGateResult out {};
    out.selectedMode = select_runpm_mode(in.runpmOptIn, in.ppPlatformCaps);
    if (!in.runpmOptIn) {
        out.blockerMask |= kBlockRunPmDisabled;
    } else if (out.selectedMode == RunPmMode::Unsupported) {
        out.blockerMask |= kBlockModeUnsupported;
    }
    if (in.quarantined) {
        out.blockerMask |= kBlockQuarantined;
    }
    if (in.activeDisplayCount > 0u) {
        out.blockerMask |= kBlockActiveDisplay;
    }
    if (in.liveUserBar0MmapCount > 0u) {
        out.blockerMask |= kBlockLiveBar0Mmap;
    }
    if (in.inFlightSubmits > 0u || in.pendingWorkCount > 0u) {
        out.blockerMask |= kBlockBusyWork;
    }
    if (!audio_allows_d3(in.audioState)) {
        out.blockerMask |= kBlockAudioNotD3;
    }
    if (in.idleElapsedMs < in.idleThresholdMs) {
        out.blockerMask |= kBlockIdleNotElapsed;
    }
    out.allowed = (out.blockerMask == kBlockNone);
    return out;
}

constexpr const char *primary_blocker_name(uint32_t blockerMask) {
    if (blockerMask == kBlockNone) return "none";
    if (blockerMask & kBlockQuarantined)     return "quarantined";
    if (blockerMask & kBlockRunPmDisabled)   return "runpm-disabled";
    if (blockerMask & kBlockModeUnsupported) return "smu-cap-unsupported";
    if (blockerMask & kBlockActiveDisplay)   return "active-display";
    if (blockerMask & kBlockLiveBar0Mmap)    return "live-bar0-mmap";
    if (blockerMask & kBlockBusyWork)        return "busy-work";
    if (blockerMask & kBlockAudioNotD3)      return "func1-audio-awake";
    if (blockerMask & kBlockIdleNotElapsed)  return "idle-hysteresis";
    return "blocked";
}

// Overflow/underflow-safe live userspace BAR0 mmap refcount helpers.
constexpr bool bar0_mmap_acquire(uint32_t &count) {
    if (count == UINT32_MAX) return false;
    ++count;
    return true;
}

constexpr bool bar0_mmap_release(uint32_t &count) {
    if (count == 0u) return false;
    --count;
    return true;
}

// ---- Transparent Runtime Wake Barrier State Machine ------------------------

enum class RuntimePmState : uint8_t {
    Active = 0,
    EnteringD3 = 1,
    D3Baco = 2,
    Waking = 3,
    Quarantined = 4,
};

enum class AcquireAction : uint8_t {
    Proceed = 0,        // Active: activeRefs incremented; caller proceeds
    TriggerWake = 1,    // Designated wake leader (D3Baco -> Waking)
    WaitForWake = 2,    // Concurrent waiter serialized until wake finishes
    FailQuarantined = 3,
};

constexpr const char *runtime_pm_state_name(RuntimePmState st) {
    switch (st) {
    case RuntimePmState::Active:      return "D0";
    case RuntimePmState::EnteringD3:  return "entering-D3";
    case RuntimePmState::D3Baco:      return "D3hot";
    case RuntimePmState::Waking:      return "waking";
    case RuntimePmState::Quarantined: return "quarantined";
    }
    return "unknown";
}

struct RuntimePmBarrier {
    RuntimePmState state              { RuntimePmState::Active };
    RunPmMode      activeMode         { RunPmMode::Disabled };
    uint32_t       activeRefs         { 0u };
    uint32_t       waitingClients     { 0u };
    bool           wakeLeaderActive   { false };
    bool           cancelPendingEnter { false };
    uint32_t       enterCount         { 0u };
    uint32_t       wakeCount          { 0u };
    uint32_t       abortEnterCount    { 0u };

    bool try_begin_enter_d3(const EntryGateInput &in, uint32_t *blockerMaskOut = nullptr) {
        EntryGateResult gate = eval_entry_gate(in);
        if (state == RuntimePmState::Quarantined) {
            gate.blockerMask |= kBlockQuarantined;
            gate.allowed = false;
        }
        if (state != RuntimePmState::Active || activeRefs > 0u || waitingClients > 0u || wakeLeaderActive) {
            gate.blockerMask |= kBlockBusyWork;
            gate.allowed = false;
        }
        if (blockerMaskOut) *blockerMaskOut = gate.blockerMask;
        if (!gate.allowed) return false;

        state = RuntimePmState::EnteringD3;
        activeMode = gate.selectedMode;
        cancelPendingEnter = false;
        return true;
    }

    // Abort EnteringD3 before ArmD3/D3hot hardware commit (e.g. client arrived
    // mid-prepare or BACO VRAM eviction refused OOM). Returns waiters to signal.
    uint32_t abort_enter_d3() {
        if (state != RuntimePmState::EnteringD3) return 0u;
        state = RuntimePmState::Active;
        activeMode = RunPmMode::Disabled;
        cancelPendingEnter = false;
        ++abortEnterCount;
        return waitingClients;
    }

    // Commit EnteringD3 -> D3Baco. Returns true when clients queued during entry
    // so caller broadcasts waiters to trigger an immediate transparent wake.
    bool finish_enter_d3() {
        if (state != RuntimePmState::EnteringD3) return false;
        state = RuntimePmState::D3Baco;
        ++enterCount;
        return cancelPendingEnter || waitingClients > 0u;
    }

    // Called by every client open / VRAM map / GPU or VCN submit under barrier lock.
    AcquireAction acquire_client() {
        switch (state) {
        case RuntimePmState::Quarantined:
            return AcquireAction::FailQuarantined;
        case RuntimePmState::Active:
            if (activeRefs == UINT32_MAX) return AcquireAction::FailQuarantined;
            ++activeRefs;
            return AcquireAction::Proceed;
        case RuntimePmState::EnteringD3:
            cancelPendingEnter = true;
            if (waitingClients != UINT32_MAX) ++waitingClients;
            return AcquireAction::WaitForWake;
        case RuntimePmState::D3Baco:
            state = RuntimePmState::Waking;
            wakeLeaderActive = true;
            cancelPendingEnter = false;
            return AcquireAction::TriggerWake;
        case RuntimePmState::Waking:
            if (waitingClients != UINT32_MAX) ++waitingClients;
            return AcquireAction::WaitForWake;
        }
        return AcquireAction::FailQuarantined;
    }

    // Called by a waiter after waking from its condition variable.
    AcquireAction retry_after_wait() {
        if (waitingClients > 0u) --waitingClients;
        return acquire_client();
    }

    // Called by the wake leader once hardware exit + ReBAR verify finishes.
    // On success, transfers an activeRef to the wake leader atomically so the
    // GPU cannot re-enter D3 before queued waiters acquire their references.
    uint32_t finish_wake(bool wakeOk) {
        if (state != RuntimePmState::Waking || !wakeLeaderActive) return 0u;
        wakeLeaderActive = false;
        if (!wakeOk) {
            state = RuntimePmState::Quarantined;
            return waitingClients;
        }
        state = RuntimePmState::Active;
        ++wakeCount;
        if (activeRefs < UINT32_MAX) ++activeRefs;
        return waitingClients;
    }

    bool release_client() {
        if (activeRefs == 0u) return false;
        --activeRefs;
        return true;
    }

    void quarantine() {
        state = RuntimePmState::Quarantined;
        wakeLeaderActive = false;
        cancelPendingEnter = false;
    }
};

} // namespace garnet_baco
