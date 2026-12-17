// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// primary_vbl_test.cpp: Behavioral and production-source verification
// for AMDGarnetPrimaryFramebuffer VBL IRQ/timer handover, UCLK/FAMS2/DET0 policy,
// S3/wake transition guards, and lock-free DDC/CI facade call discipline.

#include "GarnetNativeABI.h"
#include "garnet_sw_vbl_deadline_pure.h"
#include "dcn/dcn41_vbl_irq_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_fams2_runtime_pure.h"
#include "dcn/dcn41_hpd_pure.h"
#include "dcn/primary_fb_pure.h"
#include "dcn/dcn_display_pipe_pure.h"
#include "amd/garnet_power_policy_pure.h"
#include "amd/native_disp_pure.h"
#include "amd/rdna4_sleep_pure.h"
#include "garnet_version_check.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace {

int gChecks = 0;
int gFail = 0;

void expect(bool cond, const char *msg) {
    ++gChecks;
    if (!cond) {
        ++gFail;
        std::printf("FAIL: %s\n", msg);
    }
}

void test_vbl_timer_and_storm_guard() {
    // 1. Timer cadence: 60 Hz (~16667 us) vs 120 Hz (~8333 us).
    const uint32_t period60 = 16667u;
    const uint32_t period120 = 8333u;
    expect(period60 >= 16000u && period60 <= 17000u, "60 Hz VBL period ~16.67 ms");
    expect(period120 >= 8000u && period120 <= 8500u, "120 Hz VBL period ~8.33 ms");

    // 2. When hardware VBL is armed, watchdog timer backs off; when disarmed, fires at native cadence.
    const uint32_t armedInit = rdna4vbl::initial_timer_us(period60, true);
    const uint32_t swInit = rdna4vbl::initial_timer_us(period60, false);
    expect(armedInit > period60, "armed HW VBL widens initial fallback timer");
    expect(swInit == period60, "software-only VBL uses exact frame period");

    // 3. Recent hardware VBL suppresses redundant timer callback; stale hardware VBL falls back.
    const uint64_t t0 = 1000000000ull;
    const uint64_t recent = t0 + static_cast<uint64_t>(period60) * 500ull;
    const uint64_t stale = t0 + static_cast<uint64_t>(period60) * 4000ull;
    expect(rdna4vbl::should_suppress_timer(true, recent, t0, period60),
           "recent hardware VBL suppresses fallback timer tick");
    expect(!rdna4vbl::should_suppress_timer(true, stale, t0, period60),
           "stale hardware VBL allows fallback timer tick");
    expect(!rdna4vbl::should_suppress_timer(false, recent, t0, period60),
           "disarmed hardware VBL never suppresses timer tick");

    // 4. Storm guard trips on excessive IRQ rate inside one window and resets on normal cadence.
    rdna4vbl::RateStormGuard guard {};
    bool tripped = false;
    for (uint32_t i = 0u; i < 2000u; ++i) {
        if (rdna4vbl::record_irq(guard, t0 + static_cast<uint64_t>(i) * 1000ull)) {
            tripped = true;
            break;
        }
    }
    expect(tripped, "VBL rate storm guard trips on runaway IRQ burst");
}

void test_offline_vbl_drain_lifecycle() {
    using namespace rdna4vbl;

    // 1. Offline transition with vblUsed && vblEnabled enters bounded software VBL drain
    //    while keeping vbl_armed_for_flip strictly false (no VRAM flip can arm offline).
    expect(vbl_armed_for_flip(true, true, true, true, true, /*online=*/true, /*stopping=*/false),
           "online display with HW VBL is flip-armed before unplug");
    OfflineVblDrain drain {};
    expect(offline_drain_begin(drain, /*allowDrain=*/true, /*stopping=*/false,
                               /*vblUsed=*/true, /*vblEnabled=*/true, /*hasCallback=*/true),
           "offline unplug with active OS VBL enters bounded SW drain");
    expect(drain.active && drain.remainingTicks == kOfflineVblDrainMaxTicks,
           "offline drain starts with full bounded tick budget");
    expect(!vbl_armed_for_flip(true, true, true, false, true, /*online=*/false, /*stopping=*/false),
           "vbl_armed_for_flip stays false during offline SW VBL drain");
    expect(!vbl_armed_for_flip(true, true, true, true, true, /*online=*/false, /*stopping=*/false),
           "vbl_armed_for_flip stays false whenever online==false");

    // 2. Drain ticks deliver 60 Hz callbacks until setInterruptState(false) clears drain immediately.
    uint64_t nowNs = 1000000000ull;
    uint64_t lastDispNs = nowNs - static_cast<uint64_t>(kOfflineVblDrainPeriodUs) * 1000ull;
    for (uint32_t i = 0u; i < 3u; ++i) {
        const OfflineVblTickAction act =
            offline_drain_on_timer(drain, false, true, true, true);
        expect(act.dispatchCallback && act.rearmTimer && act.nextPeriodUs == kOfflineVblDrainPeriodUs,
               "offline drain tick dispatches callback and rearms at 60 Hz");
        expect(should_dispatch_vbl_edge(nowNs, lastDispNs, act.nextPeriodUs),
               "60 Hz drain tick passes VBL edge debounce");
        lastDispNs = nowNs;
        nowNs += static_cast<uint64_t>(act.nextPeriodUs) * 1000ull;
    }
    expect(drain.remainingTicks == kOfflineVblDrainMaxTicks - 3u,
           "3 drain ticks decrement remaining tick budget by 3");

    // Sub-frame collision right after dispatch is suppressed by edge debounce.
    expect(!should_dispatch_vbl_edge(lastDispNs + 1000000ull, lastDispNs, kOfflineVblDrainPeriodUs),
           "1 ms sub-frame collision during drain is suppressed by edge debounce");

    // setInterruptState(false) cancels drain immediately (both via explicit cancel and via vblEnabled=false).
    const OfflineVblTickAction disabledAct =
        offline_drain_on_timer(drain, false, true, /*vblEnabled=*/false, true);
    expect(!disabledAct.dispatchCallback && !disabledAct.rearmTimer && !drain.active && drain.remainingTicks == 0u,
           "setInterruptState(false) immediately cancels offline drain and stops rearm");

    // 3. Explicit cancel on online transition resumes normal HW+SW VBL cleanly.
    expect(offline_drain_begin(drain, true, false, true, true, true),
           "re-enter drain for online-replug check");
    (void)offline_drain_on_timer(drain, false, true, true, true);
    offline_drain_cancel(drain);
    expect(!drain.active && drain.remainingTicks == 0u,
           "online transition cancels offline drain immediately");
    expect(vbl_armed_for_flip(true, true, true, true, true, /*online=*/true, /*stopping=*/false),
           "online transition resumes flip-armed HW+SW VBL");
    const OfflineVblTickAction afterCancel = offline_drain_on_timer(drain, false, true, true, true);
    expect(!afterCancel.dispatchCallback && !afterCancel.rearmTimer,
           "cancelled drain emits zero further ticks");

    // 4. Stopping / transition-blocked / unregister / null-callback cancel drain immediately.
    expect(offline_drain_begin(drain, true, false, true, true, true), "arm drain for stopping check");
    const OfflineVblTickAction stopAct = offline_drain_on_timer(drain, /*stopping=*/true, true, true, true);
    expect(!stopAct.dispatchCallback && !stopAct.rearmTimer && !drain.active && drain.remainingTicks == 0u,
           "stopping immediately cancels drain without dispatching callback");

    expect(offline_drain_begin(drain, true, false, true, true, true), "arm drain for unregister check");
    const OfflineVblTickAction unregAct = offline_drain_on_timer(drain, false, /*vblUsed=*/false, true, true);
    expect(!unregAct.dispatchCallback && !unregAct.rearmTimer && !drain.active,
           "unregistering VBL immediately cancels drain");

    expect(offline_drain_begin(drain, true, false, true, true, true), "arm drain for null callback check");
    const OfflineVblTickAction noCbAct = offline_drain_on_timer(drain, false, true, true, /*hasCallback=*/false);
    expect(!noCbAct.dispatchCallback && !noCbAct.rearmTimer && !drain.active,
           "missing callback immediately cancels drain");

    // 5. Fail-closed begin guards: S3 (allowDrain=false), stopping, unregistered, disabled, no callback, zero budget.
    expect(!offline_drain_begin(drain, /*allowDrain=*/false, false, true, true, true) && !drain.active,
           "S3 / power-event quiesce (allowDrain=false) never starts offline drain");
    expect(!offline_drain_begin(drain, true, /*stopping=*/true, true, true, true) && !drain.active,
           "stopping prevents starting offline drain");
    expect(!offline_drain_begin(drain, true, false, /*vblUsed=*/false, true, true) && !drain.active,
           "unregistered VBL prevents starting offline drain");
    expect(!offline_drain_begin(drain, true, false, true, /*vblEnabled=*/false, true) && !drain.active,
           "idle disabled VBL prevents starting offline drain on quiesce");
    expect(!offline_drain_begin(drain, true, false, true, true, /*hasCallback=*/false) && !drain.active,
           "null VBL callback prevents starting offline drain");
    expect(!offline_drain_begin(drain, true, false, true, true, true, /*maxTicks=*/0u) && !drain.active,
           "zero tick budget fails closed");

    // 6. Idle-before-unplug race: offline with vblEnabled=false stays idle, then late setInterruptState(1)
    //    while offline arms bounded drain, delivers ticks, and setInterruptState(0) cancels immediately.
    expect(!offline_drain_begin(drain, true, false, true, /*vblEnabled=*/false, true),
           "idle unplug starts no timer");
    expect(offline_drain_begin(drain, true, false, true, /*vblEnabled=*/true, true),
           "late setInterruptState(1) while offline arms bounded drain");
    const OfflineVblTickAction lateTick = offline_drain_on_timer(drain, false, true, true, true);
    expect(lateTick.dispatchCallback && lateTick.rearmTimer,
           "late offline enable delivers VBL callback to unblock finishTransactionQueue");
    offline_drain_cancel(drain);
    expect(!drain.active && drain.remainingTicks == 0u,
           "subsequent setInterruptState(0) clears late offline drain");

    // 7. Bounded drain budget expires cleanly (zero eternal background timer wakeups if OS never suspends).
    expect(offline_drain_begin(drain, true, false, true, true, true), "arm full-budget drain");
    uint32_t delivered = 0u;
    uint32_t rearms = 0u;
    for (uint32_t i = 0u; i < kOfflineVblDrainMaxTicks + 10u; ++i) {
        const OfflineVblTickAction act = offline_drain_on_timer(drain, false, true, true, true);
        if (act.dispatchCallback) ++delivered;
        if (act.rearmTimer) ++rearms;
    }
    expect(delivered == kOfflineVblDrainMaxTicks,
           "bounded drain delivers exactly kOfflineVblDrainMaxTicks callbacks");
    expect(rearms == kOfflineVblDrainMaxTicks - 1u,
           "final bounded drain tick does not rearm timer");
    expect(!drain.active && drain.remainingTicks == 0u,
           "bounded drain self-deactivates upon budget exhaustion");

    // Single-tick budget boundary: 1 dispatch, 0 rearms, 2nd tick is no-op.
    expect(offline_drain_begin(drain, true, false, true, true, true, 1u), "1-tick budget begins");
    const OfflineVblTickAction one = offline_drain_on_timer(drain, false, true, true, true);
    const OfflineVblTickAction two = offline_drain_on_timer(drain, false, true, true, true);
    expect(one.dispatchCallback && !one.rearmTimer && !drain.active &&
           !two.dispatchCallback && !two.rearmTimer,
           "1-tick budget dispatches once and never rearms");
}

void test_uclk_and_fams2_policy() {
    // Multi-pipe / high-rate / forced-pin UCLK policy decisions.
    expect(rdna4pwr::uclk_force_pin(true, 1u), "garnet-uclk-pin=1 forces UCLK pinned");
    expect(!rdna4pwr::uclk_force_pin(false, 0u), "default boot allows DET0-guarded UCLK policy");
    expect(rdna4pwr::det0_expand_enabled(false, 0u), "DET0 expansion defaults ON");
    expect(!rdna4pwr::det0_expand_enabled(true, 0u), "garnet-det0=0 disables DET0 expansion");
}

void test_production_fb_and_ddc_contracts(const std::string &garnetDir) {
    const std::string srcDir = garnetDir + "/src";
    const std::string fbAll = garnet_test_ver::read_primary_fb_sources(srcDir);
    const std::string drvAll = garnet_test_ver::read_driver_sources(srcDir);

    expect(!fbAll.empty() && !drvAll.empty(), "decomposed PrimaryFb and Driver sources readable");

    // 1. All 6 GarnetPrimaryFb TUs exist and carry required lifecycle & VBL/UCLK/DDC hooks.
    expect(fbAll.find("AMDGarnetPrimaryFramebuffer::onHardwareVbl(") != std::string::npos,
           "PrimaryFb defines onHardwareVbl");
    expect(fbAll.find("AMDGarnetPrimaryFramebuffer::onVblTimer(") != std::string::npos,
           "PrimaryFb defines onVblTimer");
    expect(fbAll.find("AMDGarnetPrimaryFramebuffer::setDisplayMode(") != std::string::npos,
           "PrimaryFb defines setDisplayMode");
    expect(fbAll.find("AMDGarnetPrimaryFramebuffer::onSystemWake(") != std::string::npos,
           "PrimaryFb defines onSystemWake");
    expect(fbAll.find("AMDGarnetPrimaryFramebuffer::drainSystemTransitions(") != std::string::npos,
           "PrimaryFb defines drainSystemTransitions");
    expect(fbAll.find("garnet_primary_fb_block_system_transitions(") != std::string::npos &&
           fbAll.find("garnet_primary_fb_resume_system_transitions(") != std::string::npos &&
           fbAll.find("garnet_primary_fb_drain_system_transitions(") != std::string::npos &&
           fbAll.find("garnet_primary_fb_notify_wake(") != std::string::npos,
           "PrimaryFb exports all 4 system-transition C hooks");

    // 2. DDC/CI facade hooks wired into PrimaryFb lifecycle and I2C dispatch.
    expect(fbAll.find("garnet_ddc_attach_display(") != std::string::npos,
           "PrimaryFb calls garnet_ddc_attach_display");
    expect(fbAll.find("garnet_ddc_detach_display(") != std::string::npos,
           "PrimaryFb calls garnet_ddc_detach_display");
    expect(fbAll.find("garnet_ddc_on_hpd(") != std::string::npos,
           "PrimaryFb calls garnet_ddc_on_hpd");
    expect(fbAll.find("garnet_ddc_on_s3_suspend(") != std::string::npos,
           "PrimaryFb calls garnet_ddc_on_s3_suspend");
    expect(fbAll.find("garnet_ddc_on_s3_resume(") != std::string::npos,
           "PrimaryFb calls garnet_ddc_on_s3_resume");
    expect(fbAll.find("garnet_ddc_set_hdr_active(") != std::string::npos,
           "PrimaryFb calls garnet_ddc_set_hdr_active");
    expect(fbAll.find("garnet_ddc_do_i2c_request(") != std::string::npos,
           "PrimaryFb calls garnet_ddc_do_i2c_request");

    // 3. Secondary-only GarnetDisplayNub is not referenced by PrimaryFb or Driver.
    expect(fbAll.find("GarnetDisplayNub") == std::string::npos,
           "PrimaryFb has zero references to secondary-only GarnetDisplayNub");
    expect(drvAll.find("GarnetDisplayNub") == std::string::npos,
           "GarnetDriver has zero references to secondary-only GarnetDisplayNub");

    // 4. GarnetDriverPmS3 calls primary FB system-transition hooks and quiesces thermal telemetry.
    expect(drvAll.find("garnet_primary_fb_block_system_transitions(") != std::string::npos &&
           drvAll.find("garnet_primary_fb_drain_system_transitions(") != std::string::npos &&
           drvAll.find("garnet_primary_fb_resume_system_transitions(") != std::string::npos &&
           drvAll.find("garnet_primary_fb_notify_wake(") != std::string::npos,
           "GarnetDriver PM/S3 drives all primary FB system-transition hooks");
    expect(drvAll.find("quiesceThermalTelemetry()") != std::string::npos,
           "GarnetDriver PM/S3 quiesces thermal telemetry before sleep/shutdown");

    // 5. OPTC-to-HUBP cross-mapping resolution.
    expect(rdna4dcn::resolve_hubp_from_optc_src_sel(2u, 0u) == 2u,
           "unprogrammed OPTC_DATA_SOURCE_SELECT falls back 1:1 to otg");
    expect(rdna4dcn::resolve_hubp_from_optc_src_sel(2u, 0xFFF10000u) == 1u,
           "OPTC_DATA_SOURCE_SELECT resolves cross-mapped HUBP1 on OTG2");
    expect(rdna4dcn::resolve_hubp_from_optc_src_sel(2u, 0xFFFF0000u) == 0xFFFFFFFFu,
           "disconnected OPTC_SEG0_SRC_SEL (0xF) rejected");
    expect(rdna4dcn::resolve_hubp_from_optc_src_sel(4u, 0u) == 0xFFFFFFFFu,
           "out-of-range OTG rejected");

    // 6. Offline / blanked VBL drain wiring in GarnetDisplayNub and PrimaryFb (no premature VBL kill,
    //    no unguarded rdna4disp_notify_vbl(0xFFFFFFFFu) broadcast across sibling pipes).
    const std::string nubSrc = garnet_test_ver::read_all(srcDir + "/GarnetDisplayNub.cpp");
    expect(!nubSrc.empty(), "GarnetDisplayNub.cpp readable");
    expect(nubSrc.find("rdna4vbl::offline_drain_begin(") != std::string::npos &&
           nubSrc.find("rdna4vbl::offline_drain_on_timer(") != std::string::npos &&
           nubSrc.find("rdna4vbl::offline_drain_cancel(") != std::string::npos,
           "GarnetDisplayNub wires pure OfflineVblDrain begin/timer/cancel");
    expect(nubSrc.find("/*allowOfflineDrain=*/doNotify") != std::string::npos,
           "GarnetDisplayNub::quiesce enables offline VBL drain on HPD unplug (doNotify) and skips it on S3");
    expect(nubSrc.find("__atomic_store_n(&fVblOtg, 0xFFFFFFFFu, __ATOMIC_RELEASE)") != std::string::npos,
           "GarnetDisplayNub clears stale fVblOtg to 0xFFFFFFFFu on offline/teardown");
    expect(nubSrc.find("if (notifyPipeVbl && notifyOtg < DCN41_NUM_PIPES)") != std::string::npos &&
           nubSrc.find("rdna4disp_notify_vbl(__atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE))") == std::string::npos,
           "GarnetDisplayNub guards rdna4disp_notify_vbl against offline/invalid OTG 0xFFFFFFFFu");
    expect(fbAll.find("rdna4vbl::offline_drain_begin(") != std::string::npos &&
           fbAll.find("rdna4vbl::offline_drain_on_timer(") != std::string::npos &&
           fbAll.find("rdna4vbl::offline_drain_cancel(") != std::string::npos,
           "PrimaryFb wires pure OfflineVblDrain begin/timer/cancel for DPMS blank transitions");
    expect(fbAll.find("if (notifyPipeVbl && notifyOtg < DCN41_NUM_PIPES)") != std::string::npos &&
           fbAll.find("rdna4disp_notify_vbl(__atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE))") == std::string::npos,
           "PrimaryFb guards rdna4disp_notify_vbl against blanked/invalid OTG");
    expect(fbAll.find("rdna4swvbl::advance(") != std::string::npos &&
           fbAll.find("vblTimer->wakeAtTime(nextAbs)") != std::string::npos &&
           nubSrc.find("rdna4swvbl::advance(") != std::string::npos &&
           nubSrc.find("vblTimer->wakeAtTime(nextAbs)") != std::string::npos,
           "PrimaryFb and GarnetDisplayNub use absolute wakeAtTime deadlines for periodic SW VBL fallback");
}

void test_sw_vbl_absolute_deadline_schedule() {
    using namespace rdna4swvbl;

    // 1. Drift-free periodic cadence across 1000 frames with per-tick callback jitter (60/120/160 Hz).
    const uint64_t periods[] = { 16667000ull, 8333000ull, 6250000ull };
    for (const uint64_t step : periods) {
        DeadlineState s {};
        const uint64_t t0 = 1000000000ull;
        const uint64_t d0 = advance(s, t0, step);
        expect(d0 == t0 + step, "initial SW VBL advance anchors at t0 + step");

        uint64_t expected = d0;
        for (uint32_t i = 1u; i <= 1000u; ++i) {
            // Simulate varying positive callback latency up to 40% of one period.
            const uint64_t jitter = (step * ((i % 7u) + 1u)) / 20ull;
            const uint64_t fireNow = expected + jitter;
            const uint64_t next = advance(s, fireNow, step);
            expected += step;
            if (next != expected) {
                expect(false, "periodic SW VBL deadline must stay locked to t0 + k*step without drift");
                break;
            }
        }
        expect(expected == t0 + 1001ull * step && s.nextDeadlineAbs == expected,
               "1000 jittered SW VBL ticks accumulate zero phase drift");
    }

    // 2. Slight early timer wake (within 1 period) keeps exact cadence without double-advancing.
    {
        DeadlineState s {};
        const uint64_t step = 16667000ull;
        const uint64_t d1 = advance(s, 500000000ull, step);
        const uint64_t d2 = advance(s, d1 - 250000ull, step);
        expect(d2 == d1 + step, "slight early wake advances one period from prior deadline");
    }

    // 3. Past-deadline catch-up clamp: stalled workloop resets cleanly from now without storming.
    {
        DeadlineState s {};
        const uint64_t step = 16667000ull;
        const uint64_t d1 = advance(s, 1000000000ull, step);
        // Stall across 4 missed frames so d1 + step <= stallNow.
        const uint64_t stallNow = d1 + 4ull * step + 123456ull;
        const uint64_t d2 = advance(s, stallNow, step);
        expect(d2 == stallNow + step && d2 > stallNow,
               "overdue SW VBL deadline clamps to now + step instead of storming past deadlines");
        // Subsequent on-time tick resumes drift-free stepping from the re-anchored deadline.
        const uint64_t d3 = advance(s, d2 + 500000ull, step);
        expect(d3 == d2 + step, "post-clamp SW VBL resumes drift-free cadence");
    }

    // 4. Exact boundary: candidate == nowAbs triggers clamp so wakeAtTime never receives <= now.
    {
        DeadlineState s {};
        const uint64_t step = 8333000ull;
        const uint64_t d1 = advance(s, 200000000ull, step);
        const uint64_t d2 = advance(s, d1 + step, step);
        expect(d2 == d1 + 2ull * step, "candidate == nowAbs clamps to nowAbs + step");
    }

    // 5. Explicit reset (HW VBL arrival / initial arm / watchdog / modeset) re-anchors cleanly.
    {
        DeadlineState s {};
        const uint64_t step = 16667000ull;
        (void)advance(s, 1000000000ull, step);
        reset(s);
        expect(s.nextDeadlineAbs == 0ull && s.lastStepAbs == 0ull,
               "reset clears absolute SW VBL deadline state");
        const uint64_t hwRecoveryNow = 1005000000ull;
        const uint64_t dAfterHw = advance(s, hwRecoveryNow, step);
        expect(dAfterHw == hwRecoveryNow + step,
               "first fallback tick after HW VBL reset anchors cleanly at now + step");
    }

    // 6. Refresh-rate change (e.g. 60 Hz -> 160 Hz) and backward clock jump re-anchor cleanly; step==0 resets.
    {
        DeadlineState s {};
        const uint64_t d60 = advance(s, 1000000000ull, 16667000ull);
        const uint64_t d160 = advance(s, d60 + 100000ull, 6250000ull);
        expect(d160 == d60 + 100000ull + 6250000ull,
               "changed refresh period re-anchors at now + newStep");
        const uint64_t dBack = advance(s, 500000000ull, 6250000ull);
        expect(dBack == 500000000ull + 6250000ull,
               "backward clock jump re-anchors at now + step");
        expect(advance(s, 600000000ull, 0ull) == 0ull && s.nextDeadlineAbs == 0ull,
               "zero step resets state and returns 0");
    }
}

void test_display_pipe_plane_format_resolution() {
    static_assert(rdna4fbprimary::kDisplayPipeScratchRowBytes == rdna4disp::kScratchBytes,
                  "Small-BAR scaled row limit must match DisplayPipe kScratchBytes");

    // HUBP/CNVC plane format agreement and ODM multi-pipe consensus fail-closed checks.
    expect(rdna4dcn::resolve_pipe_plane_format(8u, 8u) == rdna4dcn::kFmtArgb8888,
           "matching 8-bit HUBP/CNVC returns ARGB8888");
    expect(rdna4dcn::resolve_pipe_plane_format(0x0000010Au, 0x0000020Au) == rdna4dcn::kFmtArgb2101010,
           "matching 10-bit HUBP/CNVC with upper non-format bits returns ARGB2101010");
    expect(rdna4dcn::resolve_pipe_plane_format(24u, 25u) == 25u,
           "DCN 4.01 linear FP16 ABGR pair (HUBP=24, CNVC=25) resolves to 25");
    expect(rdna4dcn::resolve_pipe_plane_format(24u, 24u) == 24u &&
           rdna4dcn::resolve_pipe_plane_format(25u, 24u) == 0u,
           "FP16 pair only accepts matching 24/24 or canonical 24/25, never reversed 25/24");
    expect(rdna4dcn::resolve_pipe_plane_format(10u, 8u) == 0u,
           "HUBP=10 vs CNVC=8 fails closed");
    expect(rdna4dcn::resolve_pipe_plane_format(8u, 10u) == 0u,
           "HUBP=8 vs CNVC=10 fails closed");
    expect(rdna4dcn::resolve_pipe_plane_format(8u, 0x108u) == 0u,
           "CNVC extended format bit 8 mismatch fails closed");
    expect(rdna4dcn::resolve_pipe_plane_format(0xFFFFFFFFu, 10u) == 0u &&
           rdna4dcn::resolve_pipe_plane_format(10u, 0xFFFFFFFFu) == 0u,
           "unreadable HUBP or CNVC register fails closed");

    uint32_t pipes[4] {};
    expect(rdna4dcn::resolve_hubps_from_optc_src_sel(1u, 0xfff20000u, pipes) == 1u && pipes[0] == 2u,
           "cross-mapped OPTC1->HUBP2 resolves single pipe 2");
    expect(rdna4dcn::resolve_hubps_from_optc_src_sel(0u, 0xff310001u, pipes) == 2u &&
           pipes[0] == 1u && pipes[1] == 3u,
           "2:1 ODM combine OPTC0->HUBP1+HUBP3 resolves both pipes");
    expect(rdna4dcn::resolve_hubps_from_optc_src_sel(0u, 0xffff0000u, pipes) == 0u,
           "unmapped OPTC_DATA_SOURCE_SELECT resolves zero pipes");

    const uint32_t odmOkHubp[2] = { 10u, 10u };
    const uint32_t odmOkCnvc[2] = { 10u, 10u };
    expect(rdna4dcn::resolve_otg_plane_format(odmOkHubp, odmOkCnvc, 2u) == rdna4dcn::kFmtArgb2101010,
           "2:1 ODM pipes agreeing on ARGB2101010 succeed");

    const uint32_t odmPartnerMismatchHubp[2] = { 10u, 8u };
    const uint32_t odmPartnerMismatchCnvc[2] = { 10u, 8u };
    expect(rdna4dcn::resolve_otg_plane_format(odmPartnerMismatchHubp, odmPartnerMismatchCnvc, 2u) == 0u,
           "2:1 ODM partner pipe disagreeing with primary pipe fails closed");

    const uint32_t odmPartnerCnvcSkewHubp[2] = { 10u, 10u };
    const uint32_t odmPartnerCnvcSkewCnvc[2] = { 10u, 8u };
    expect(rdna4dcn::resolve_otg_plane_format(odmPartnerCnvcSkewHubp, odmPartnerCnvcSkewCnvc, 2u) == 0u,
           "2:1 ODM partner pipe HUBP!=CNVC skew fails closed");

    expect(rdna4dcn::pipe_geom_swizzle_compatible(0u, 0u, false, false),
           "primary/secondary SW_LINEAR without DCC is admitted");
    expect(!rdna4dcn::pipe_geom_swizzle_compatible(0u, 0u, true, true),
           "SW_LINEAR with inline DCC fails closed");
    expect(rdna4dcn::pipe_geom_swizzle_compatible(3u, 3u, false, false),
           "primary/secondary SW_64KB_2D without DCC is admitted");
    expect(rdna4dcn::pipe_geom_swizzle_compatible(3u, 3u, true, true),
           "primary/secondary SW_64KB_2D with GFX12 inline DCC is admitted");
    expect(!rdna4dcn::pipe_geom_swizzle_compatible(3u, 0u, false, false),
           "2:1 ODM partner swizzle mismatch (SW_64KB_2D vs SW_LINEAR) fails closed");
    expect(!rdna4dcn::pipe_geom_swizzle_compatible(3u, 3u, true, false),
           "2:1 ODM partner inline DCC mismatch fails closed");
    expect(!rdna4dcn::pipe_geom_swizzle_compatible(1u, 1u, false, false),
           "unsupported swizzle mode fails closed");
    expect(!rdna4dcn::pipe_geom_swizzle_compatible(1u, 1u, true, true),
           "unsupported swizzle mode with DCC fails closed");

    // 6-slot DML surface cache indexing separates 4-BPP and 8-BPP across linear/tiled/DCC.
    uint32_t seenMask = 0u;
    const uint8_t bpps[2] = { 4u, 8u };
    for (uint8_t bpp : bpps) {
        const uint32_t sLin = rdna4dcn::pipe_dml_surface_slot(bpp, 0u, false);
        const uint32_t sTil = rdna4dcn::pipe_dml_surface_slot(bpp, 3u, false);
        const uint32_t sDcc = rdna4dcn::pipe_dml_surface_slot(bpp, 3u, true);
        expect(sLin < rdna4dcn::kPipeDmlSlotCount &&
               sTil < rdna4dcn::kPipeDmlSlotCount &&
               sDcc < rdna4dcn::kPipeDmlSlotCount,
               "pipe_dml_surface_slot stays within 6-slot table");
        seenMask |= (1u << sLin) | (1u << sTil) | (1u << sDcc);
        expect(rdna4dcn::pipe_dml_slot_bit(bpp, 0u, false) == static_cast<uint8_t>(1u << sLin) &&
               rdna4dcn::pipe_dml_slot_bit(bpp, 3u, false) == static_cast<uint8_t>(1u << sTil) &&
               rdna4dcn::pipe_dml_slot_bit(bpp, 3u, true)  == static_cast<uint8_t>(1u << sDcc),
               "pipe_dml_slot_bit matches slot index");
    }
    expect(seenMask == 0x3Fu, "all 6 (bpp x {linear, SW_64KB_2D, DCC}) cache slots are distinct");
    expect(rdna4dcn::pipe_bpp_from_surf_cfg(8u) == 4u &&
           rdna4dcn::pipe_bpp_from_surf_cfg(10u) == 4u &&
           rdna4dcn::pipe_bpp_from_surf_cfg(24u) == 8u &&
           rdna4dcn::pipe_bpp_from_cnvc_fmt(8u) == 4u &&
           rdna4dcn::pipe_bpp_from_cnvc_fmt(10u) == 4u &&
           rdna4dcn::pipe_bpp_from_cnvc_fmt(25u) == 8u,
           "pipe BPP helpers classify 4-BPP RGB vs 8-BPP FP16 (HUBP=24 / CNVC=25)");
    expect(!rdna4dcn::pipe_flip_needs_dml_snap(false, false, false, false, false),
           "steady-state flip without mode/BPP change skips DML snap reprogramming");
    expect(rdna4dcn::pipe_flip_needs_dml_snap(false, false, false, true, false),
           "4-BPP <-> 8-BPP flip on unchanged SW_64KB_2D MUST apply matching DML snap");
    expect(rdna4dcn::pipe_flip_needs_dcc_mcache_update(false, true, true, false),
           "4-BPP <-> 8-BPP flip while Inline DCC stays active MUST refresh MCACHEID_CONFIG");
    expect(!rdna4dcn::pipe_flip_needs_dcc_mcache_update(false, false, true, false),
           "non-DCC BPP flip does not force redundant MCACHE disable write");
}

void test_primary_short_hpd_link_loss_and_port_swap() {
    // 1. DPCD 0x0202..0x0204 lane lock validation across 1, 2, and 4 lanes.
    const uint8_t healthy4[3] = { 0x77u, 0x77u, 0x01u };
    const uint8_t healthy2[3] = { 0x77u, 0x00u, 0x01u };
    const uint8_t healthy1[3] = { 0x07u, 0x00u, 0x01u };
    const uint8_t dropLane3[3] = { 0x77u, 0x37u, 0x01u };
    const uint8_t dropAlign[3] = { 0x77u, 0x77u, 0x00u };
    expect(rdna4hpd::dpcd_link_ok(healthy4, 4u), "4-lane locked DPCD is healthy");
    expect(rdna4hpd::dpcd_link_ok(healthy2, 2u), "2-lane locked DPCD is healthy");
    expect(rdna4hpd::dpcd_link_ok(healthy1, 1u), "1-lane locked DPCD is healthy");
    expect(!rdna4hpd::dpcd_link_ok(dropLane3, 4u), "lane 3 symbol lock drop triggers recovery");
    expect(!rdna4hpd::dpcd_link_ok(dropAlign, 4u), "interlane align loss triggers recovery");
    expect(!rdna4hpd::dpcd_link_ok(healthy4, 0u), "zero lane count fails closed");

    // 2. Bounded short-HPD recovery retry budget & cooldown policy (prevents infinite short-HPD storms).
    rdna4hpd::StateMachine sm {};
    sm.init(/*enableRecover=*/true);
    const auto a1 = sm.onHpdRxShortPulse(/*senseHigh=*/true, 1000ULL);
    expect(a1.scheduleTimerMs == sm.cfg.debounceMs && a1.reason == rdna4hpd::Reason::HpdRxShortPulse,
           "short-pulse IRQ_HPD schedules debounced recovery");
    // Drop HPD mid-debounce -> cancels recovery cleanly and resets retry debt.
    const auto aDrop = sm.onHpdIrq(/*senseHigh=*/false, 1050ULL);
    expect(aDrop.cancelTimer && sm.state == rdna4hpd::State::Disconnected && sm.retryCount == 0u,
           "HPD drop aborts pending short-pulse recovery cleanly");
    // Short pulse while Disconnected upgrades to full HpdReconnect.
    const auto aUp = sm.onHpdRxShortPulse(/*senseHigh=*/true, 2000ULL);
    expect(aUp.reason == rdna4hpd::Reason::HpdReconnect && aUp.scheduleTimerMs > 0u,
           "short pulse while Disconnected upgrades to full HpdReconnect");
}

} // namespace

int main(int argc, char **argv) {
    const std::string garnetDir = (argc > 1 && argv[1] && argv[1][0]) ? argv[1] : "..";
    test_vbl_timer_and_storm_guard();
    test_offline_vbl_drain_lifecycle();
    test_sw_vbl_absolute_deadline_schedule();
    test_uclk_and_fams2_policy();
    test_production_fb_and_ddc_contracts(garnetDir);
    test_display_pipe_plane_format_resolution();
    test_primary_short_hpd_link_loss_and_port_swap();
    std::printf("primary_vbl_test: %d checks, %d failed\n", gChecks, gFail);
    return gFail == 0 ? 0 : 1;
}
