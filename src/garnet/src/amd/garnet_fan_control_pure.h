// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure fan-control arbiter, firmware-resident safety floor curve synthesis,
// thermal override hysteresis, stale-telemetry failsafe, and power-event rules.

#pragma once

#include <stdint.h>

#include "../GarnetSmcOps.h"
#include "../GarnetUserClientABI.h"
#include "smu14_od_pure.h"

namespace garnet_fan {

using amdgpu::smu14_od::kNumOdFanCurvePoints;
using amdgpu::smu14_od::OdFanCurve;
using amdgpu::smu14_od::OdFanLimits;

// Default monotonic temperature breakpoints (C) and firmware-resident floor PWM (%).
constexpr uint8_t kDefaultTempPoints[kNumOdFanCurvePoints] = { 40u, 60u, 75u, 85u, 95u };
constexpr uint8_t kDefaultFloorPwm[kNumOdFanCurvePoints]   = { 0u,  0u,  40u, 80u, 100u };

// Software thermal override trigger and hysteresis release thresholds (C).
constexpr int32_t kOverrideEdgeTriggerC    = 90;
constexpr int32_t kOverrideHotspotTriggerC = 100;
constexpr int32_t kOverrideVramTriggerC    = 98;
constexpr int32_t kOverrideEdgeReleaseC    = 80;
constexpr int32_t kOverrideHotspotReleaseC = 90;
constexpr int32_t kOverrideVramReleaseC    = 88;

// Stale telemetry failsafe window in MANUAL mode (3 s without a fresh SMU sample).
constexpr uint64_t kStaleThresholdNs = 3000000000ull;

// Fallback max-RPM estimate when no tachometer reading has been observed yet.
constexpr uint32_t kDefaultRpmEstMax = 3000u;

// garnet-fanctl boot-arg: default ON unless explicitly set to 0.
constexpr bool fanctl_boot_enabled(bool present, uint32_t value) {
    return !present || value != 0u;
}

enum class FanMode : uint32_t {
    Auto     = GARNET_FAN_MODE_AUTO,
    Manual   = GARNET_FAN_MODE_MANUAL,
    Override = GARNET_FAN_MODE_OVERRIDE,
};

enum class FanAction : uint8_t {
    None             = 0u,
    WriteManualCurve = 1u,
    WriteZeroRpmAuto = 2u,
    WriteRestoreAuto = 3u,
};

enum class PowerEvent : uint8_t {
    S3Suspend   = 0u,
    S5Shutdown  = 1u,
    Hung        = 2u,
    Mode1Reset  = 3u,
    BacoEnter   = 4u,
    ResumeReady = 5u,
};

enum class FanReason : uint32_t {
    Ok                    = 0u,
    DisabledBootArg       = 1u,
    SmuOffline            = 2u,
    UnverifiedIfVersion   = 3u,
    PptableReadFailed     = 4u,
    PptableLayoutMismatch = 5u,
    OdUnsupported         = 6u,
    OdReadFailed          = 7u,
    PmfwReject            = 8u,
    Suspended             = 9u,
    Hung                  = 10u,
    StaleTelemetry        = 11u,
    ThermalOverride       = 12u,
    NoBaseline            = 13u,
};

constexpr const char *fan_reason_name(FanReason r) {
    switch (r) {
    case FanReason::Ok:                    return "ok";
    case FanReason::DisabledBootArg:       return "disabled-bootarg";
    case FanReason::SmuOffline:            return "smu-offline";
    case FanReason::UnverifiedIfVersion:   return "unverified-if-ver";
    case FanReason::PptableReadFailed:     return "pptable-read-failed";
    case FanReason::PptableLayoutMismatch: return "pptable-layout-mismatch";
    case FanReason::OdUnsupported:         return "od-unsupported";
    case FanReason::OdReadFailed:          return "od-read-failed";
    case FanReason::PmfwReject:            return "pmfw-reject";
    case FanReason::Suspended:             return "suspended";
    case FanReason::Hung:                  return "hung";
    case FanReason::StaleTelemetry:        return "stale-telemetry";
    case FanReason::ThermalOverride:       return "thermal-override";
    case FanReason::NoBaseline:            return "no-baseline";
    default:                               return "unknown";
    }
}

constexpr const char *fan_mode_name(FanMode m) {
    switch (m) {
    case FanMode::Auto:     return "auto";
    case FanMode::Manual:   return "manual";
    case FanMode::Override: return "override";
    default:                return "unknown";
    }
}

constexpr const char *fan_source_name(uint32_t src) {
    switch (src) {
    case GARNET_FAN_SRC_CLI: return "cli";
    case GARNET_FAN_SRC_APP: return "app";
    case GARNET_FAN_SRC_SMC: return "smc";
    default:                 return "none";
    }
}

constexpr uint32_t fan_clamp_pct(const OdFanLimits &limits, uint32_t pct) {
    const uint32_t hi = (limits.pwmMax > 0u && limits.pwmMax <= 100u) ? limits.pwmMax : 100u;
    const uint32_t lo = (limits.pwmMin <= hi) ? limits.pwmMin : hi;
    if (pct < lo) return lo;
    if (pct > hi) return hi;
    return pct;
}

// Synthesizes a 5-point monotonic firmware-resident floor curve:
//   pwm_i = clamp(max(user_pct, floor[i]), limitMin, min(limitMax, 100))
// High-temperature breakpoint always saturates to the upper PWM bound (100% on standard tables).
constexpr OdFanCurve fan_synth_curve(const OdFanLimits &limits,
                                     uint32_t userPct,
                                     const uint8_t floorPwm[kNumOdFanCurvePoints] = kDefaultFloorPwm,
                                     const uint8_t baseTemp[kNumOdFanCurvePoints] = kDefaultTempPoints) {
    OdFanCurve out {};
    const uint8_t tMin = limits.tempMin;
    const uint8_t tMax = (limits.tempMax >= tMin) ? limits.tempMax : tMin;

    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        uint8_t t = baseTemp[i];
        if (t < tMin) t = tMin;
        if (t > tMax) t = tMax;
        out.tempC[i] = t;
    }

    // Preserve strictly increasing temperature points whenever range allows.
    for (uint32_t i = 1u; i < kNumOdFanCurvePoints; ++i) {
        if (out.tempC[i] <= out.tempC[i - 1u]) {
            const uint32_t bumped = static_cast<uint32_t>(out.tempC[i - 1u]) + 1u;
            out.tempC[i] = (bumped <= tMax) ? static_cast<uint8_t>(bumped) : tMax;
        }
    }
    for (uint32_t i = kNumOdFanCurvePoints - 1u; i > 0u; --i) {
        if (out.tempC[i - 1u] >= out.tempC[i]) {
            if (out.tempC[i] > tMin) {
                out.tempC[i - 1u] = static_cast<uint8_t>(out.tempC[i] - 1u);
            } else {
                out.tempC[i - 1u] = tMin;
            }
        }
    }

    uint32_t prevPwm = 0u;
    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        const uint32_t fl = floorPwm[i];
        const uint32_t desired = (userPct > fl) ? userPct : fl;
        uint32_t clamped = fan_clamp_pct(limits, desired);
        if (clamped < prevPwm) clamped = prevPwm;
        out.pwmPct[i] = static_cast<uint8_t>(clamped);
        prevPwm = clamped;
    }
    return out;
}

// Evaluates thermal override with 90/100/98 C trigger and 80/90/88 C release hysteresis.
// When prevOverride is true, release requires at least one valid sensor and every valid
// sensor at or below its release threshold.
constexpr bool fan_override_eval(bool edgeValid, int32_t edgeC,
                                 bool hotValid, int32_t hotC,
                                 bool vramValid, int32_t vramC,
                                 bool prevOverride) {
    if ((edgeValid && edgeC >= kOverrideEdgeTriggerC) ||
        (hotValid  && hotC  >= kOverrideHotspotTriggerC) ||
        (vramValid && vramC >= kOverrideVramTriggerC)) {
        return true;
    }
    if (!prevOverride) return false;
    if (!edgeValid && !hotValid && !vramValid) return true;
    const bool edgeCool = !edgeValid || edgeC <= kOverrideEdgeReleaseC;
    const bool hotCool  = !hotValid  || hotC  <= kOverrideHotspotReleaseC;
    const bool vramCool = !vramValid || vramC <= kOverrideVramReleaseC;
    return !(edgeCool && hotCool && vramCool);
}

constexpr bool fan_override_eval(int32_t edgeC, int32_t hotC, int32_t vramC, bool prevOverride) {
    return fan_override_eval(edgeC > 0, edgeC, hotC > 0, hotC, vramC > 0, vramC, prevOverride);
}

constexpr bool fan_stale(uint64_t lastOkNs, uint64_t nowNs,
                         uint64_t thresholdNs = kStaleThresholdNs) {
    if (lastOkNs == 0ull) return true;
    if (nowNs < lastOkNs) return false;
    return (nowNs - lastOkNs) >= thresholdNs;
}

// Gate blocking all OD writes during suspend/wake/quarantine/hang/BACO transitions.
constexpr bool fan_can_write_smu(bool smuOnline, bool sleepPending, bool wakeUnverified,
                                 bool powerQuarantined, bool hung, bool suspended) {
    return smuOnline && !sleepPending && !wakeUnverified &&
           !powerQuarantined && !hung && !suspended;
}

// Lockless seqlock cache for non-blocking SMC read_fan callbacks.
struct FanStateSeqlock {
    uint32_t seq         = 0u;
    uint32_t valid       = 0u;
    uint32_t mode        = 0u;
    uint32_t source      = 0u;
    uint32_t userPct     = 0u;
    uint32_t limitMinPct = 0u;
    uint32_t limitMaxPct = 0u;
    uint32_t rpmEstMax   = 0u;
    uint32_t overrideOn  = 0u;
    uint32_t allowed     = 0u;
    uint32_t suspended   = 0u;
    uint32_t reason      = 0u;
};

inline void fan_seqlock_write(FanStateSeqlock &c, const GarnetFanState &s) {
    const uint32_t seq = __atomic_load_n(&c.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&c.seq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.valid, s.valid, __ATOMIC_RELAXED);
    __atomic_store_n(&c.mode, s.mode, __ATOMIC_RELAXED);
    __atomic_store_n(&c.source, s.source, __ATOMIC_RELAXED);
    __atomic_store_n(&c.userPct, s.user_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.limitMinPct, s.limit_min_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.limitMaxPct, s.limit_max_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.rpmEstMax, s.rpm_est_max, __ATOMIC_RELAXED);
    __atomic_store_n(&c.overrideOn, s.override, __ATOMIC_RELAXED);
    __atomic_store_n(&c.allowed, s.allowed, __ATOMIC_RELAXED);
    __atomic_store_n(&c.suspended, s.suspended, __ATOMIC_RELAXED);
    __atomic_store_n(&c.reason, s.reason, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.seq, seq + 2u, __ATOMIC_RELEASE);
}

inline bool fan_seqlock_read(const FanStateSeqlock &c, GarnetFanState *out) {
    if (!out) return false;
    for (uint32_t tries = 0u; tries < 8u; ++tries) {
        const uint32_t s1 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) continue;
        GarnetFanState tmp {};
        tmp.valid         = __atomic_load_n(&c.valid, __ATOMIC_RELAXED);
        tmp.mode          = __atomic_load_n(&c.mode, __ATOMIC_RELAXED);
        tmp.source        = __atomic_load_n(&c.source, __ATOMIC_RELAXED);
        tmp.user_pct      = __atomic_load_n(&c.userPct, __ATOMIC_RELAXED);
        tmp.limit_min_pct = __atomic_load_n(&c.limitMinPct, __ATOMIC_RELAXED);
        tmp.limit_max_pct = __atomic_load_n(&c.limitMaxPct, __ATOMIC_RELAXED);
        tmp.rpm_est_max   = __atomic_load_n(&c.rpmEstMax, __ATOMIC_RELAXED);
        tmp.override      = __atomic_load_n(&c.overrideOn, __ATOMIC_RELAXED);
        tmp.allowed       = __atomic_load_n(&c.allowed, __ATOMIC_RELAXED);
        tmp.suspended     = __atomic_load_n(&c.suspended, __ATOMIC_RELAXED);
        tmp.reason        = __atomic_load_n(&c.reason, __ATOMIC_RELAXED);
        tmp.reserved0     = 0u;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            *out = tmp;
            return true;
        }
    }
    return false;
}

// Single in-kernel arbiter: last writer wins across CLI/App/SMC, persistent by default
// with optional per-client lease that restores AUTO on clientClose.
struct FanArbiter {
    bool        bootEnabled      = true;
    bool        allowed          = false;
    bool        baselineValid    = false;
    bool        suspended        = false;
    bool        hung             = false;
    FanReason   reason           = FanReason::SmuOffline;
    OdFanLimits limits           {};
    FanMode     mode             = FanMode::Auto;
    uint32_t    source           = GARNET_FAN_SRC_NONE;
    uint32_t    userPct          = 0u;
    uint32_t    appliedMinPct    = 0u;
    bool        hasLease         = false;
    uint64_t    leaseOwnerId     = 0ull;
    bool        overrideThermal  = false;
    bool        overrideStale    = false;
    uint64_t    lastMetricsOkNs  = 0ull;
    uint32_t    rpmEstMax        = kDefaultRpmEstMax;

    void reset_init(bool bootEn, bool hwOk, FanReason failReason, const OdFanLimits &lim) {
        bootEnabled     = bootEn;
        limits          = lim;
        suspended       = false;
        mode            = FanMode::Auto;
        source          = GARNET_FAN_SRC_NONE;
        userPct         = 0u;
        appliedMinPct   = 0u;
        hasLease        = false;
        leaseOwnerId    = 0ull;
        overrideThermal = false;
        overrideStale   = false;
        lastMetricsOkNs = 0ull;

        if (!bootEn) {
            allowed       = false;
            baselineValid = hwOk;
            reason        = FanReason::DisabledBootArg;
        } else if (hung) {
            allowed       = false;
            baselineValid = false;
            reason        = FanReason::Hung;
        } else if (!hwOk) {
            allowed       = false;
            baselineValid = false;
            reason        = failReason;
        } else {
            allowed       = true;
            baselineValid = true;
            reason        = FanReason::Ok;
        }
    }

    void note_observed_rpm(uint32_t rpm, uint32_t pwmPct) {
        if (rpm > rpmEstMax && rpm <= 10000u) {
            rpmEstMax = rpm;
        }
        if (rpm > 0u && pwmPct >= 20u && pwmPct <= 100u) {
            const uint32_t est = (rpm * 100u) / pwmPct;
            if (est > rpmEstMax && est <= 10000u) {
                rpmEstMax = est;
            }
        }
    }

    bool watchdog_should_arm() const {
        return (mode == FanMode::Manual || mode == FanMode::Override) &&
               allowed && baselineValid && !suspended && !hung;
    }

    bool request_set(uint32_t reqMode, uint32_t reqPct, uint32_t reqSource,
                     bool lease, uint64_t ownerId, uint64_t nowNs, bool canWriteSmu,
                     FanAction *outAction, OdFanCurve *outCurve) {
        if (outAction) *outAction = FanAction::None;
        if (reqMode != GARNET_FAN_MODE_AUTO && reqMode != GARNET_FAN_MODE_MANUAL) return false;
        if (reqPct > 100u) return false;
        if (!bootEnabled || !allowed || !baselineValid || suspended || hung || !canWriteSmu) {
            return false;
        }

        if (reqMode == GARNET_FAN_MODE_AUTO) {
            mode            = FanMode::Auto;
            source          = reqSource;
            userPct         = 0u;
            appliedMinPct   = 0u;
            hasLease        = false;
            leaseOwnerId    = 0ull;
            overrideThermal = false;
            overrideStale   = false;
            reason          = FanReason::Ok;
            if (outAction) *outAction = FanAction::WriteRestoreAuto;
            return true;
        }

        // 0% maps to firmware AUTO + FanZeroRpmEnable=1 without software temp gating.
        if (reqPct == 0u) {
            mode            = FanMode::Auto;
            source          = reqSource;
            userPct         = 0u;
            appliedMinPct   = 0u;
            hasLease        = false;
            leaseOwnerId    = 0ull;
            overrideThermal = false;
            overrideStale   = false;
            reason          = FanReason::Ok;
            if (outAction) *outAction = FanAction::WriteZeroRpmAuto;
            return true;
        }

        const uint32_t clamped = fan_clamp_pct(limits, reqPct);
        const OdFanCurve curve = fan_synth_curve(limits, clamped);
        source       = reqSource;
        userPct      = clamped;
        hasLease     = lease;
        leaseOwnerId = lease ? ownerId : 0ull;

        // If already in thermal override, store the new target for hysteresis release
        // without issuing a manual curve write while temperatures are still critical.
        if (mode == FanMode::Override && overrideThermal) {
            appliedMinPct = 0u;
            if (outAction) *outAction = FanAction::None;
            return true;
        }

        mode            = FanMode::Manual;
        appliedMinPct   = curve.pwmPct[0];
        overrideThermal = false;
        overrideStale   = false;
        lastMetricsOkNs = nowNs;
        reason          = FanReason::Ok;
        if (outCurve)  *outCurve  = curve;
        if (outAction) *outAction = FanAction::WriteManualCurve;
        return true;
    }

    void on_client_close(uint64_t ownerId, bool canWriteSmu, FanAction *outAction) {
        if (outAction) *outAction = FanAction::None;
        if (!hasLease || ownerId == 0ull || leaseOwnerId != ownerId) {
            return;
        }
        hasLease        = false;
        leaseOwnerId    = 0ull;
        mode            = FanMode::Auto;
        userPct         = 0u;
        appliedMinPct   = 0u;
        overrideThermal = false;
        overrideStale   = false;
        if (allowed && baselineValid && !suspended && !hung && canWriteSmu) {
            reason = FanReason::Ok;
            if (outAction) *outAction = FanAction::WriteRestoreAuto;
        }
    }

    void on_watchdog_tick(uint64_t nowNs, bool metricsFreshOk,
                          bool edgeValid, int32_t edgeC,
                          bool hotValid, int32_t hotC,
                          bool vramValid, int32_t vramC,
                          bool canWriteSmu,
                          FanAction *outAction, OdFanCurve *outCurve) {
        if (outAction) *outAction = FanAction::None;
        if (mode == FanMode::Auto || !allowed || !baselineValid || suspended || hung || !canWriteSmu) {
            return;
        }

        if (metricsFreshOk) {
            lastMetricsOkNs = nowNs;
        }
        const bool staleNow = fan_stale(lastMetricsOkNs, nowNs);
        const bool thermalNow = metricsFreshOk
            ? fan_override_eval(edgeValid, edgeC, hotValid, hotC, vramValid, vramC, overrideThermal)
            : overrideThermal;

        if (mode == FanMode::Manual) {
            if (thermalNow || staleNow) {
                overrideThermal = thermalNow;
                overrideStale   = staleNow;
                mode            = FanMode::Override;
                appliedMinPct   = 0u;
                reason          = thermalNow ? FanReason::ThermalOverride : FanReason::StaleTelemetry;
                if (outAction) *outAction = FanAction::WriteRestoreAuto;
            }
            return;
        }

        // Mode == Override
        overrideThermal = thermalNow;
        overrideStale   = staleNow;
        if (!overrideThermal && !overrideStale) {
            const uint32_t clamped = fan_clamp_pct(limits, userPct);
            const OdFanCurve curve = fan_synth_curve(limits, clamped);
            mode          = FanMode::Manual;
            appliedMinPct = curve.pwmPct[0];
            reason        = FanReason::Ok;
            if (outCurve)  *outCurve  = curve;
            if (outAction) *outAction = FanAction::WriteManualCurve;
        } else {
            reason = overrideThermal ? FanReason::ThermalOverride : FanReason::StaleTelemetry;
        }
    }

    void on_write_result(bool ok, bool readbackOk) {
        if (ok && readbackOk) return;
        allowed         = false;
        mode            = FanMode::Auto;
        userPct         = 0u;
        appliedMinPct   = 0u;
        hasLease        = false;
        leaseOwnerId    = 0ull;
        overrideThermal = false;
        overrideStale   = false;
        reason          = FanReason::PmfwReject;
    }

    // Power transitions and hangs perform software reset only (zero SMU writes).
    void on_power_event(PowerEvent ev) {
        switch (ev) {
        case PowerEvent::S3Suspend:
        case PowerEvent::S5Shutdown:
        case PowerEvent::Mode1Reset:
        case PowerEvent::BacoEnter:
            suspended       = true;
            baselineValid   = false;
            mode            = FanMode::Auto;
            userPct         = 0u;
            appliedMinPct   = 0u;
            hasLease        = false;
            leaseOwnerId    = 0ull;
            overrideThermal = false;
            overrideStale   = false;
            if (bootEnabled && !hung) reason = FanReason::Suspended;
            break;
        case PowerEvent::Hung:
            hung            = true;
            allowed         = false;
            baselineValid   = false;
            mode            = FanMode::Auto;
            userPct         = 0u;
            appliedMinPct   = 0u;
            hasLease        = false;
            leaseOwnerId    = 0ull;
            overrideThermal = false;
            overrideStale   = false;
            reason          = FanReason::Hung;
            break;
        case PowerEvent::ResumeReady:
            suspended = false;
            break;
        }
    }

    GarnetFanState to_smc_state() const {
        GarnetFanState s {};
        s.valid         = 1u;
        s.mode          = static_cast<uint32_t>(mode);
        s.source        = source;
        s.user_pct      = userPct;
        s.limit_min_pct = limits.pwmMin;
        s.limit_max_pct = limits.pwmMax;
        s.rpm_est_max   = rpmEstMax;
        s.override      = (mode == FanMode::Override) ? 1u : 0u;
        s.allowed       = (allowed && baselineValid && !suspended && !hung) ? 1u : 0u;
        s.suspended     = suspended ? 1u : 0u;
        s.reason        = static_cast<uint32_t>(reason);
        s.reserved0     = 0u;
        return s;
    }

    RDNA4FanState to_uc_state(uint32_t liveRpm, uint32_t livePwmPct) const {
        RDNA4FanState s {};
        s.version         = RDNA4_FAN_ABI_VERSION;
        s.mode            = static_cast<uint32_t>(mode);
        s.source          = source;
        s.user_pct        = userPct;
        s.applied_min_pct = appliedMinPct;
        s.limit_min_pct   = limits.pwmMin;
        s.limit_max_pct   = limits.pwmMax;
        s.override        = (mode == FanMode::Override) ? 1u : 0u;
        s.allowed         = (allowed && baselineValid && !suspended && !hung) ? 1u : 0u;
        s.fan_rpm         = liveRpm;
        s.fan_pwm_pct     = livePwmPct;
        s.reason          = static_cast<uint32_t>(reason);
        return s;
    }
};

} // namespace garnet_fan
