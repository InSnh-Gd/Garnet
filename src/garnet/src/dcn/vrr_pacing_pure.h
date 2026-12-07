// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure integer VBlank / VRR target-present pacing state machine supporting
// presentAtTime frame-time scheduling, LFC frame doubling below minRefreshHz,
// deadline clamping, and jitter hysteresis to suppress brightness/refresh flicker.

#pragma once

#include <stdint.h>

namespace rdna4vrrpace {

constexpr uint64_t kNsPerSec             = 1000000000ull;
constexpr uint32_t kMinSaneRefreshHz     = 20u;
constexpr uint32_t kMaxSaneRefreshHz     = 1000u;
constexpr uint32_t kMinRefreshSpanHz     = 5u;
constexpr uint32_t kMaxOtgVTotalLines    = 32768u;
constexpr uint64_t kMinPixelClockHz      = 1000000ull;      // 1 MHz
constexpr uint64_t kMaxPixelClockHz      = 10000000000ull;  // 10 GHz (prevents uint64_t mul overflow)
constexpr uint64_t kMinHTotal            = 64ull;
constexpr uint64_t kMaxHTotal            = 65536ull;        // prevents hTotal * 1e6 overflow
constexpr uint32_t kMaxOtgInstances      = 4u;
constexpr uint32_t kDefaultHystPermille  = 35u;  // 3.5% period deadband
constexpr uint32_t kDefaultLfcHoldFrames = 3u;
constexpr uint32_t kDefaultMaxLfcMult    = 4u;
constexpr uint64_t kDefaultSlackNs       = 500000ull;    // 0.5 ms
constexpr uint64_t kMaxDeadlineSlackNs   = 50000000ull;  // 50 ms
constexpr uint64_t kMaxTargetAheadNs     = 250000000ull; // 250 ms clamp

struct PacerConfig {
    bool     enabled            { false };
    uint32_t otg                { 0u };
    uint32_t minRefreshHz       { 0u };
    uint32_t maxRefreshHz       { 0u };
    uint32_t vTotalMin          { 0u };
    uint32_t vTotalMax          { 0u };
    uint32_t nominalVTotal      { 0u };
    uint64_t pixelClockHz       { 0ull }; // optional exact timing for V_TOTAL math
    uint64_t hTotal             { 0ull };
    uint32_t hysteresisPermille { kDefaultHystPermille };
    uint32_t lfcHoldFrames      { kDefaultLfcHoldFrames };
    uint32_t maxLfcMultiplier   { kDefaultMaxLfcMult };
    uint64_t deadlineSlackNs    { kDefaultSlackNs };
};

struct PresentPlan {
    bool     valid               { false };
    bool     vrrActive           { false };
    bool     lfcActive           { false };
    bool     hysteresisHeld      { false };
    bool     deadlineClamped     { false };
    uint32_t lfcMultiplier       { 1u };
    uint32_t targetVTotal        { 0u };
    uint32_t targetVTotalReg     { 0u }; // 0-based DCN OTG register value
    uint64_t requestedIntervalNs { 0ull };
    uint64_t effectivePeriodNs   { 0ull };
    uint64_t scheduledFlipNs     { 0ull };
};

struct PacerState {
    PacerConfig cfg {};
    bool        configured         { false };
    bool        lfcCapable         { false };
    uint64_t    minPeriodNs        { 0ull };
    uint64_t    maxPeriodNs        { 0ull };
    uint64_t    lastVblNs          { 0ull };
    uint64_t    lastPresentNs      { 0ull };
    uint64_t    activePeriodNs     { 0ull };
    uint32_t    activeVTotal       { 0u };
    uint32_t    activeLfcMult      { 1u };
    uint32_t    lfcBelowCount      { 0u };
    uint64_t    scheduledPresents  { 0ull };
    uint64_t    lfcEngagements     { 0ull };
    uint64_t    hysteresisSuppressed { 0ull };
    uint64_t    deadlineClamps     { 0ull };
    uint64_t    vblObservations    { 0ull };
};

constexpr bool config_valid(const PacerConfig &cfg) {
    if (!cfg.enabled) return false;
    if (cfg.otg >= kMaxOtgInstances) return false;
    if (cfg.minRefreshHz < kMinSaneRefreshHz || cfg.maxRefreshHz > kMaxSaneRefreshHz) return false;
    if (cfg.maxRefreshHz <= cfg.minRefreshHz || (cfg.maxRefreshHz - cfg.minRefreshHz) < kMinRefreshSpanHz) {
        return false;
    }
    if (cfg.vTotalMin < 2u || cfg.vTotalMax <= cfg.vTotalMin || cfg.vTotalMax > kMaxOtgVTotalLines) {
        return false;
    }
    if (cfg.nominalVTotal != 0u &&
        (cfg.nominalVTotal < 2u || cfg.vTotalMin < cfg.nominalVTotal || cfg.vTotalMax < cfg.nominalVTotal)) {
        return false;
    }
    if (cfg.pixelClockHz != 0ull || cfg.hTotal != 0ull) {
        if (cfg.pixelClockHz < kMinPixelClockHz || cfg.pixelClockHz > kMaxPixelClockHz) return false;
        if (cfg.hTotal < kMinHTotal || cfg.hTotal > kMaxHTotal) return false;
    }
    if (cfg.hysteresisPermille > 250u) return false;
    if (cfg.maxLfcMultiplier < 1u || cfg.maxLfcMultiplier > 8u) return false;
    if (cfg.deadlineSlackNs > kMaxDeadlineSlackNs) return false;
    return true;
}

inline uint32_t vtotal_for_period(const PacerState &st, uint64_t periodNs) {
    uint64_t p = periodNs;
    if (p < st.minPeriodNs) p = st.minPeriodNs;
    if (p > st.maxPeriodNs) p = st.maxPeriodNs;

    uint64_t vt = st.cfg.vTotalMin;
    if (st.cfg.pixelClockHz != 0ull && st.cfg.hTotal != 0ull) {
        // Compute in kHz to keep (p * pixelClockKhz) well below 2^64 without 128-bit division.
        const uint64_t pixKhz = st.cfg.pixelClockHz / 1000ull;
        const uint64_t denom  = st.cfg.hTotal * 1000000ull;
        if (pixKhz != 0ull && denom != 0ull) {
            vt = (p * pixKhz + denom / 2ull) / denom;
        }
    } else if (st.maxPeriodNs > st.minPeriodNs) {
        const uint64_t spanPeriod = st.maxPeriodNs - st.minPeriodNs;
        const uint64_t spanLines  = static_cast<uint64_t>(st.cfg.vTotalMax - st.cfg.vTotalMin);
        const uint64_t offset     = p - st.minPeriodNs;
        vt = static_cast<uint64_t>(st.cfg.vTotalMin) + (offset * spanLines + spanPeriod / 2ull) / spanPeriod;
    }

    if (vt < st.cfg.vTotalMin) vt = st.cfg.vTotalMin;
    if (vt > st.cfg.vTotalMax) vt = st.cfg.vTotalMax;
    return static_cast<uint32_t>(vt);
}

inline void reset(PacerState &st) {
    st = PacerState{};
}

// Only explicit presentAtTime deadlines drive VRR V_TOTAL stretch; unpaced
// desktop flips (targetPresentNs == 0) stay at nominal max-refresh timing.
constexpr bool should_drive_vrr_for_present(uint64_t targetPresentNs) {
    return targetPresentNs != 0ull;
}

inline void reset_to_nominal(PacerState &st) {
    if (!st.configured) return;
    st.lastPresentNs  = 0ull;
    st.activePeriodNs = st.minPeriodNs;
    st.activeVTotal   = st.cfg.vTotalMin;
    st.activeLfcMult  = 1u;
    st.lfcBelowCount  = 0u;
}

inline bool init(PacerState &st, const PacerConfig &cfg) {
    reset(st);
    if (!config_valid(cfg)) return false;

    st.cfg = cfg;
    if (st.cfg.lfcHoldFrames == 0u) st.cfg.lfcHoldFrames = kDefaultLfcHoldFrames;
    st.minPeriodNs = kNsPerSec / static_cast<uint64_t>(cfg.maxRefreshHz);
    st.maxPeriodNs = kNsPerSec / static_cast<uint64_t>(cfg.minRefreshHz);
    if (st.minPeriodNs == 0ull || st.maxPeriodNs <= st.minPeriodNs) {
        reset(st);
        return false;
    }

    st.lfcCapable     = (cfg.maxRefreshHz >= 2u * cfg.minRefreshHz) && (cfg.maxLfcMultiplier >= 2u);
    st.activePeriodNs = st.minPeriodNs;
    st.activeVTotal   = cfg.vTotalMin;
    st.activeLfcMult  = 1u;
    st.configured     = true;
    return true;
}

inline void observe_vbl(PacerState &st, uint64_t vblNowNs) {
    if (!st.configured || vblNowNs == 0ull) return;
    if (vblNowNs >= st.lastVblNs) {
        st.lastVblNs = vblNowNs;
    }
    st.vblObservations += 1ull;
}

inline PresentPlan schedule_present(PacerState &st, uint64_t nowNs, uint64_t targetPresentNs) {
    PresentPlan plan {};
    if (!st.configured) return plan;

    uint64_t flipNs = nowNs;
    bool clamped = false;

    if (targetPresentNs != 0ull) {
        if (targetPresentNs <= nowNs || (targetPresentNs - nowNs) <= st.cfg.deadlineSlackNs) {
            flipNs = nowNs;
            clamped = true;
        } else {
            const uint64_t ahead = targetPresentNs - nowNs;
            if (ahead > kMaxTargetAheadNs) {
                flipNs = (nowNs <= UINT64_MAX - kMaxTargetAheadNs)
                             ? (nowNs + kMaxTargetAheadNs)
                             : UINT64_MAX;
                clamped = true;
            } else {
                flipNs = targetPresentNs - st.cfg.deadlineSlackNs;
            }
        }
    }

    if (clamped) {
        st.deadlineClamps += 1ull;
    }

    // Derive requested frame interval from either prior scheduled present or deadline delta.
    uint64_t reqIntervalNs = st.minPeriodNs;
    if (st.lastPresentNs != 0ull && flipNs > st.lastPresentNs) {
        reqIntervalNs = flipNs - st.lastPresentNs;
    } else if (targetPresentNs > nowNs) {
        const uint64_t ahead = targetPresentNs - nowNs;
        reqIntervalNs = (ahead > kMaxTargetAheadNs) ? kMaxTargetAheadNs : ahead;
    }

    // LFC frame doubling when content frame interval exceeds maxPeriodNs (below minRefreshHz).
    const bool wasLfc = (st.activeLfcMult > 1u);
    uint32_t mult = 1u;
    uint64_t candPeriodNs = reqIntervalNs;

    if (reqIntervalNs > st.maxPeriodNs) {
        if (st.lfcCapable) {
            mult = 2u;
            while (mult < st.cfg.maxLfcMultiplier && (reqIntervalNs / mult) > st.maxPeriodNs) {
                ++mult;
            }
            candPeriodNs = reqIntervalNs / mult;
            if (candPeriodNs < st.minPeriodNs) candPeriodNs = st.minPeriodNs;
            if (candPeriodNs > st.maxPeriodNs) candPeriodNs = st.maxPeriodNs;
            st.lfcBelowCount = 0u;
            if (!wasLfc) st.lfcEngagements += 1ull;
        } else {
            candPeriodNs = st.maxPeriodNs;
            mult = 1u;
        }
    } else if (wasLfc) {
        // Exit hysteresis: stay in LFC until frame intervals stay cleanly below maxPeriodNs.
        const uint64_t exitMargin = (st.maxPeriodNs * st.cfg.hysteresisPermille) / 1000ull;
        const uint64_t exitThresh = (st.maxPeriodNs > exitMargin) ? (st.maxPeriodNs - exitMargin) : st.maxPeriodNs;
        if (reqIntervalNs <= exitThresh) {
            st.lfcBelowCount += 1u;
            if (st.lfcBelowCount >= st.cfg.lfcHoldFrames) {
                mult = 1u;
                st.lfcBelowCount = 0u;
                candPeriodNs = (reqIntervalNs < st.minPeriodNs) ? st.minPeriodNs : reqIntervalNs;
            } else {
                mult = st.activeLfcMult;
                candPeriodNs = reqIntervalNs / mult;
                if (candPeriodNs < st.minPeriodNs) candPeriodNs = st.minPeriodNs;
                if (candPeriodNs > st.maxPeriodNs) candPeriodNs = st.maxPeriodNs;
            }
        } else {
            st.lfcBelowCount = 0u;
            mult = st.activeLfcMult;
            candPeriodNs = reqIntervalNs / mult;
            if (candPeriodNs < st.minPeriodNs) candPeriodNs = st.minPeriodNs;
            if (candPeriodNs > st.maxPeriodNs) candPeriodNs = st.maxPeriodNs;
        }
    } else {
        if (candPeriodNs < st.minPeriodNs) candPeriodNs = st.minPeriodNs;
        if (candPeriodNs > st.maxPeriodNs) candPeriodNs = st.maxPeriodNs;
    }

    // Period jitter hysteresis deadband to avoid VTotal oscillation on small frame-time jitter.
    const bool modeChanged = ((mult > 1u) != wasLfc) || (mult != st.activeLfcMult);
    const uint64_t delta = (candPeriodNs >= st.activePeriodNs)
                               ? (candPeriodNs - st.activePeriodNs)
                               : (st.activePeriodNs - candPeriodNs);
    const uint64_t deadband = (st.activePeriodNs * st.cfg.hysteresisPermille) / 1000ull;

    bool hystHeld = false;
    if (st.scheduledPresents > 0ull && !modeChanged && delta <= deadband) {
        hystHeld = true;
        st.hysteresisSuppressed += 1ull;
    } else {
        st.activePeriodNs = candPeriodNs;
        st.activeVTotal   = vtotal_for_period(st, candPeriodNs);
        st.activeLfcMult  = mult;
    }

    st.lastPresentNs = flipNs;
    st.scheduledPresents += 1ull;

    plan.valid               = true;
    plan.vrrActive           = true;
    plan.lfcActive           = (st.activeLfcMult > 1u);
    plan.hysteresisHeld      = hystHeld;
    plan.deadlineClamped     = clamped;
    plan.lfcMultiplier       = st.activeLfcMult;
    plan.targetVTotal        = st.activeVTotal;
    plan.targetVTotalReg     = (st.activeVTotal > 0u) ? (st.activeVTotal - 1u) : 0u;
    plan.requestedIntervalNs = reqIntervalNs;
    plan.effectivePeriodNs   = st.activePeriodNs;
    plan.scheduledFlipNs     = flipNs;
    return plan;
}

} // namespace rdna4vrrpace
