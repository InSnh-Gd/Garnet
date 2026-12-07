// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "dcn/vrr_pacing_pure.h"

#include <cstdint>
#include <cstdio>

namespace {

int gChecks = 0;
int gFail   = 0;

void expect(bool cond, const char *msg) {
    ++gChecks;
    if (!cond) {
        ++gFail;
        std::printf("FAIL: %s\n", msg);
    }
}

rdna4vrrpace::PacerConfig make_generic_48_144_cfg() {
    // Generic 2560x1440@144Hz-class timing: hTotal=2720, vTotalMin=1481, pixClk=580.0 MHz
    // -> 144 Hz ~= 1481 lines, 48 Hz ~= 4443 lines.
    rdna4vrrpace::PacerConfig cfg {};
    cfg.enabled       = true;
    cfg.minRefreshHz  = 48u;
    cfg.maxRefreshHz  = 144u;
    cfg.nominalVTotal = 1481u;
    cfg.vTotalMin     = 1481u;
    cfg.vTotalMax     = 4443u;
    cfg.pixelClockHz  = 580000000ull;
    cfg.hTotal        = 2720ull;
    return cfg;
}

void test_nominal_vrr_48_to_144() {
    rdna4vrrpace::PacerState st {};
    const auto cfg = make_generic_48_144_cfg();
    expect(rdna4vrrpace::init(st, cfg), "48-144 Hz pacer initializes");
    expect(st.lfcCapable, "48-144 Hz panel is LFC capable (144 >= 2*48)");

    uint64_t t = 1000000000ull;
    rdna4vrrpace::observe_vbl(st, t);
    expect(st.vblObservations == 1ull && st.lastVblNs == t, "VBL observation recorded");

    // 144 Hz (~6.944 ms) presentAtTime target.
    auto p144 = rdna4vrrpace::schedule_present(st, t, t + 6944444ull);
    expect(p144.valid && p144.vrrActive && !p144.lfcActive, "144 Hz target schedules native VRR");
    expect(p144.targetVTotal == cfg.vTotalMin && p144.targetVTotalReg == cfg.vTotalMin - 1u,
           "144 Hz uses vTotalMin");

    // 100 Hz (10.0 ms) interval.
    const uint64_t t100 = p144.scheduledFlipNs + 10000000ull;
    auto p100 = rdna4vrrpace::schedule_present(st, t100 - 2000000ull, t100 + cfg.deadlineSlackNs);
    expect(p100.valid && !p100.lfcActive && !p100.hysteresisHeld, "100 Hz step updates VRR period");
    expect(p100.targetVTotal > p144.targetVTotal && p100.targetVTotal < cfg.vTotalMax,
           "100 Hz targetVTotal strictly between vTotalMin and vTotalMax");

    // 60 Hz (16.667 ms) interval.
    const uint64_t t60 = p100.scheduledFlipNs + 16666667ull;
    auto p60 = rdna4vrrpace::schedule_present(st, t60 - 2000000ull, t60 + cfg.deadlineSlackNs);
    expect(p60.valid && !p60.lfcActive, "60 Hz schedules native VRR");
    expect(p60.targetVTotal > p100.targetVTotal && p60.targetVTotal <= cfg.vTotalMax,
           "60 Hz targetVTotal > 100 Hz targetVTotal");

    // 48 Hz (20.833 ms) lower bound.
    const uint64_t t48 = p60.scheduledFlipNs + 20833333ull;
    auto p48 = rdna4vrrpace::schedule_present(st, t48 - 2000000ull, t48 + cfg.deadlineSlackNs);
    expect(p48.valid && !p48.lfcActive, "48 Hz stays in native VRR at lower bound");
    expect(p48.targetVTotal >= p60.targetVTotal && p48.targetVTotal <= cfg.vTotalMax,
           "48 Hz targetVTotal stays within hardware ceiling");
}

void test_lfc_doubling_and_exit_hysteresis() {
    rdna4vrrpace::PacerState st {};
    const auto cfg = make_generic_48_144_cfg();
    expect(rdna4vrrpace::init(st, cfg), "LFC pacer initializes");

    // Seed baseline at 60 Hz.
    uint64_t cur = 2000000000ull;
    auto p0 = rdna4vrrpace::schedule_present(st, cur, cur + 16666667ull);
    expect(p0.valid && !p0.lfcActive, "initial 60 Hz frame is native VRR");
    cur = p0.scheduledFlipNs;

    // Drop to 30 fps (33.333 ms > 20.833 ms maxPeriodNs) -> LFC 2x doubling (60 Hz panel refresh).
    cur += 33333333ull;
    auto p30 = rdna4vrrpace::schedule_present(st, cur - 2000000ull, cur + cfg.deadlineSlackNs);
    expect(p30.valid && p30.lfcActive && p30.lfcMultiplier == 2u,
           "30 fps engages 2x LFC doubling on 48-144 Hz panel");
    expect(p30.effectivePeriodNs >= st.minPeriodNs && p30.effectivePeriodNs <= st.maxPeriodNs,
           "LFC sub-frame period stays inside native VRR range");
    expect(st.lfcEngagements == 1ull, "LFC engagement counted");

    // Drop further to 20 fps (50.0 ms) -> LFC 3x (60 Hz panel refresh, 50/3 = 16.67 ms <= 20.83 ms).
    cur = p30.scheduledFlipNs + 50000000ull;
    auto p20 = rdna4vrrpace::schedule_present(st, cur - 2000000ull, cur + cfg.deadlineSlackNs);
    expect(p20.valid && p20.lfcActive && p20.lfcMultiplier == 3u,
           "20 fps engages 3x LFC multiplication");

    // Return to 60 fps (16.67 ms): LFC exit hysteresis holds LFC for lfcHoldFrames-1 frames
    // and exits cleanly on the lfcHoldFrames-th consecutive native-range frame.
    cur = p20.scheduledFlipNs;
    for (uint32_t i = 0u; i < cfg.lfcHoldFrames - 1u; ++i) {
        cur += 16666667ull;
        auto hold = rdna4vrrpace::schedule_present(st, cur - 2000000ull, cur + cfg.deadlineSlackNs);
        expect(hold.lfcActive, "LFC exit hysteresis prevents premature flicker");
    }
    cur += 16666667ull;
    auto exited = rdna4vrrpace::schedule_present(st, cur - 2000000ull, cur + cfg.deadlineSlackNs);
    expect(!exited.lfcActive && exited.lfcMultiplier == 1u,
           "LFC exits cleanly to 1x native VRR after sustained native frame rate");

    // Non-LFC display (e.g. 48-75 Hz, max < 2*min) never engages LFC doubling and clamps cleanly.
    rdna4vrrpace::PacerConfig noLfcCfg {};
    noLfcCfg.enabled      = true;
    noLfcCfg.minRefreshHz = 48u;
    noLfcCfg.maxRefreshHz = 75u;
    noLfcCfg.vTotalMin    = 1125u;
    noLfcCfg.vTotalMax    = 1757u;
    rdna4vrrpace::PacerState noLfcSt {};
    expect(rdna4vrrpace::init(noLfcSt, noLfcCfg) && !noLfcSt.lfcCapable, "48-75 Hz marks lfcCapable=false");
    auto n0 = rdna4vrrpace::schedule_present(noLfcSt, 1000000000ull, 1000000000ull + 15000000ull);
    auto n1 = rdna4vrrpace::schedule_present(noLfcSt, n0.scheduledFlipNs + 30000000ull, 0ull);
    expect(n1.valid && !n1.lfcActive && n1.lfcMultiplier == 1u && n1.targetVTotal == noLfcCfg.vTotalMax,
           "non-LFC panel clamps slow frame cleanly to vTotalMax");
}

void test_jitter_hysteresis_and_deadline_clamping() {
    rdna4vrrpace::PacerState st {};
    const auto cfg = make_generic_48_144_cfg();
    expect(rdna4vrrpace::init(st, cfg), "hysteresis pacer initializes");

    // Lock onto 80 Hz (12.5 ms).
    uint64_t t = 5000000000ull;
    auto base = rdna4vrrpace::schedule_present(st, t, t + 12500000ull);
    const uint32_t lockedVt = base.targetVTotal;
    t = base.scheduledFlipNs;

    // +/- 2% jitter (12.75 ms and 12.25 ms) is within 3.5% deadband -> must hold targetVTotal steady.
    t += 12750000ull;
    auto j1 = rdna4vrrpace::schedule_present(st, t, 0ull);
    expect(j1.hysteresisHeld && j1.targetVTotal == lockedVt, "+2% jitter suppressed by hysteresis deadband");

    t += 12250000ull;
    auto j2 = rdna4vrrpace::schedule_present(st, t, 0ull);
    expect(j2.hysteresisHeld && j2.targetVTotal == lockedVt, "-2% jitter suppressed by hysteresis deadband");
    expect(st.hysteresisSuppressed == 2ull, "hysteresis suppression counter tracks held frames");

    // Past deadline clamps to nowNs; extreme future deadline clamps to nowNs + kMaxTargetAheadNs.
    const uint64_t nowPast = t + 15000000ull;
    auto pastPlan = rdna4vrrpace::schedule_present(st, nowPast, nowPast - 5000000ull);
    expect(pastPlan.deadlineClamped && pastPlan.scheduledFlipNs == nowPast, "past presentAtTime clamps to now");

    const uint64_t nowFar = nowPast + 10000000ull;
    auto farPlan = rdna4vrrpace::schedule_present(st, nowFar, nowFar + 2000000000ull);
    expect(farPlan.deadlineClamped && farPlan.scheduledFlipNs == nowFar + rdna4vrrpace::kMaxTargetAheadNs,
           "extreme future presentAtTime clamps to kMaxTargetAheadNs");
    expect(st.deadlineClamps == 2ull, "deadline clamp counter tracks both clamps");
}

void test_invalid_bounds_fail_closed() {
    rdna4vrrpace::PacerState st {};
    auto bad = make_generic_48_144_cfg();

    bad.enabled = false;
    expect(!rdna4vrrpace::init(st, bad) && !st.configured, "disabled config fails closed");

    bad = make_generic_48_144_cfg();
    bad.minRefreshHz = 144u;
    bad.maxRefreshHz = 144u;
    expect(!rdna4vrrpace::init(st, bad), "minHz == maxHz fails closed");

    bad = make_generic_48_144_cfg();
    bad.minRefreshHz = 60u;
    bad.maxRefreshHz = 62u;
    expect(!rdna4vrrpace::init(st, bad), "narrow span < 5 Hz fails closed");

    bad = make_generic_48_144_cfg();
    bad.vTotalMin = 5000u;
    bad.vTotalMax = 4000u;
    expect(!rdna4vrrpace::init(st, bad), "inverted vTotal bounds fail closed");

    bad = make_generic_48_144_cfg();
    bad.vTotalMax = 40000u;
    expect(!rdna4vrrpace::init(st, bad), "vTotalMax above 15-bit OTG ceiling fails closed");

    bad = make_generic_48_144_cfg();
    bad.nominalVTotal = 2000u;
    bad.vTotalMin = 1481u;
    expect(!rdna4vrrpace::init(st, bad), "vTotalMin below nominalVTotal fails closed");

    bad = make_generic_48_144_cfg();
    bad.hTotal = 0ull;
    expect(!rdna4vrrpace::init(st, bad), "pixelClock without hTotal fails closed");

    // Overflow upper-bound guards must fail closed.
    bad = make_generic_48_144_cfg();
    bad.pixelClockHz = rdna4vrrpace::kMaxPixelClockHz + 1ull;
    expect(!rdna4vrrpace::init(st, bad), "excessive pixelClockHz fails closed against uint64 overflow");

    bad = make_generic_48_144_cfg();
    bad.hTotal = rdna4vrrpace::kMaxHTotal + 1ull;
    expect(!rdna4vrrpace::init(st, bad), "excessive hTotal fails closed against uint64 overflow");

    bad = make_generic_48_144_cfg();
    bad.deadlineSlackNs = rdna4vrrpace::kMaxDeadlineSlackNs + 1ull;
    expect(!rdna4vrrpace::init(st, bad), "excessive deadlineSlackNs fails closed");

    bad = make_generic_48_144_cfg();
    bad.otg = rdna4vrrpace::kMaxOtgInstances;
    expect(!rdna4vrrpace::init(st, bad), "out-of-range OTG index fails closed");

    auto uninitPlan = rdna4vrrpace::schedule_present(st, 1000000000ull, 1010000000ull);
    expect(!uninitPlan.valid && !uninitPlan.vrrActive, "unconfigured pacer fails closed on schedule_present");

    // Near-UINT64_MAX timestamps must saturate without unsigned wraparound.
    rdna4vrrpace::PacerState satSt {};
    expect(rdna4vrrpace::init(satSt, make_generic_48_144_cfg()), "saturation test pacer initializes");
    const uint64_t nearMax = UINT64_MAX - 1000000ull;
    auto satPlan = rdna4vrrpace::schedule_present(satSt, nearMax - 300000000ull, UINT64_MAX);
    expect(satPlan.valid && satPlan.deadlineClamped && satPlan.scheduledFlipNs <= UINT64_MAX &&
               satPlan.scheduledFlipNs >= nearMax - 300000000ull,
           "near-UINT64_MAX targetPresentNs clamps without wraparound");

    // Unpaced desktop presents (targetPresentNs == 0) must not drive VRR stretch and
    // reset_to_nominal restores nominal vTotalMin and clears LFC/lastPresentNs.
    expect(!rdna4vrrpace::should_drive_vrr_for_present(0ull) &&
               rdna4vrrpace::should_drive_vrr_for_present(1ull),
           "should_drive_vrr_for_present requires non-zero targetPresentNs");
    rdna4vrrpace::PacerState deskSt {};
    const auto deskCfg = make_generic_48_144_cfg();
    expect(rdna4vrrpace::init(deskSt, deskCfg), "desktop nominal-reset pacer initializes");
    (void)rdna4vrrpace::schedule_present(deskSt, 1000000000ull, 1033333333ull);
    expect(deskSt.activeLfcMult > 1u && deskSt.activeVTotal > deskCfg.vTotalMin,
           "paced 30 fps frame enters LFC and stretches activeVTotal");
    rdna4vrrpace::reset_to_nominal(deskSt);
    expect(deskSt.configured && deskSt.activeLfcMult == 1u && deskSt.lfcBelowCount == 0u &&
               deskSt.activeVTotal == deskCfg.vTotalMin && deskSt.activePeriodNs == deskSt.minPeriodNs &&
               deskSt.lastPresentNs == 0ull,
           "reset_to_nominal restores max-refresh vTotalMin and clears LFC state");
}

} // namespace

int main() {
    test_nominal_vrr_48_to_144();
    test_lfc_doubling_and_exit_hysteresis();
    test_jitter_hysteresis_and_deadline_clamping();
    test_invalid_bounds_fail_closed();

    if (gFail != 0) {
        std::printf("vrr_pacing_test: %d/%d FAILED\n", gFail, gChecks);
        return 1;
    }
    std::printf("vrr_pacing_test: ALL PASS (%d checks)\n", gChecks);
    return 0;
}
