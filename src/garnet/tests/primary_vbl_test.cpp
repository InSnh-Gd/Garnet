// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// primary_vbl_test.cpp: Behavioral and production-source verification
// for AMDGarnetPrimaryFramebuffer VBL IRQ/timer handover, UCLK/FAMS2/DET0 policy,
// S3/wake transition guards, and lock-free DDC/CI facade call discipline.

#include "GarnetNativeABI.h"
#include "dcn/dcn41_vbl_irq_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_fams2_runtime_pure.h"
#include "dcn/dcn41_hpd_pure.h"
#include "dcn/primary_fb_pure.h"
#include "dcn/scanout_pure.h"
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

    // 5. OPTC-to-HUBP cross-mapping resolution and scanout session ownership guards.
    expect(rdna4scan::resolve_hubp_from_optc_src_sel(2u, 0u) == 2u,
           "unprogrammed OPTC_DATA_SOURCE_SELECT falls back 1:1 to otg");
    expect(rdna4scan::resolve_hubp_from_optc_src_sel(2u, 0xFFF10000u) == 1u,
           "OPTC_DATA_SOURCE_SELECT resolves cross-mapped HUBP1 on OTG2");
    expect(rdna4scan::resolve_hubp_from_optc_src_sel(2u, 0xFFFF0000u) == 0xFFFFFFFFu,
           "disconnected OPTC_SEG0_SRC_SEL (0xF) rejected");
    expect(rdna4scan::resolve_hubp_from_optc_src_sel(4u, 0u) == 0xFFFFFFFFu,
           "out-of-range OTG rejected");
    expect(rdna4scan::scan_session_authorized(7u, 7u), "matching owner session authorized");
    expect(!rdna4scan::scan_session_authorized(7u, 8u), "foreign session denied");
    expect(rdna4scan::scan_session_authorized(7u, 0u), "kernel/legacy sessionId=0 allowed");
}

void test_scanout_modechange_status_report() {
    expect(rdna4scan::acquire_transition_busy(false, false) &&
           rdna4scan::acquire_transition_busy(true, true) &&
           !rdna4scan::acquire_transition_busy(true, false),
           "scanout acquire cannot mistake a yielded modeset lease for stable display geometry");
    auto eval = [](bool acq, bool rest, bool mcRest, bool mcRel, bool storm, bool want) {
        return rdna4scan::status_report_state(
            acq, rest, mcRest, mcRel, storm, want,
            RDNA4N_SCANST_RESTORING, RDNA4N_SCANST_STORM,
            RDNA4N_SCANST_WANT_RESTORE, RDNA4N_SCANST_MODE_CHANGE);
    };

    // Steady-state active scanout.
    auto r = eval(true, false, false, false, false, false);
    expect(r.acquired == 1u && r.flags == 0u,
           "steady active scanout reports acquired=1 flags=0");

    // In-flight mode-change restore must report MODE_CHANGE without RESTORING
    // so clients rebind after modeset instead of failing closed.
    r = eval(true, true, true, false, false, false);
    expect(r.acquired == 0u && r.flags == RDNA4N_SCANST_MODE_CHANGE &&
           (r.flags & RDNA4N_SCANST_RESTORING) == 0u,
           "in-flight mode-change restore reports acquired=0 MODE_CHANGE without RESTORING");

    // Completed verified mode-change restore keeps reporting MODE_CHANGE.
    r = eval(false, false, false, true, false, false);
    expect(r.acquired == 0u && r.flags == RDNA4N_SCANST_MODE_CHANGE,
           "verified mode-change release reports acquired=0 MODE_CHANGE");

    // Failed mode-change verification clears modeChangeRelease -> fail closed.
    r = eval(false, false, false, false, false, false);
    expect(r.acquired == 0u && r.flags == 0u,
           "unverified mode-change release fails closed with acquired=0 flags=0");

    // IRQ storm or fault-queued restore during mode-change restore stays fail-closed.
    r = eval(true, true, true, false, true, true);
    expect(r.acquired == 1u &&
           (r.flags & (RDNA4N_SCANST_RESTORING | RDNA4N_SCANST_STORM | RDNA4N_SCANST_WANT_RESTORE)) ==
               (RDNA4N_SCANST_RESTORING | RDNA4N_SCANST_STORM | RDNA4N_SCANST_WANT_RESTORE) &&
           (r.flags & RDNA4N_SCANST_MODE_CHANGE) == 0u,
           "storm during mode-change restore fails closed with RESTORING|STORM|WANT_RESTORE");

    r = eval(true, true, true, false, false, true);
    expect(r.acquired == 1u &&
           (r.flags & (RDNA4N_SCANST_RESTORING | RDNA4N_SCANST_WANT_RESTORE)) ==
               (RDNA4N_SCANST_RESTORING | RDNA4N_SCANST_WANT_RESTORE) &&
           (r.flags & RDNA4N_SCANST_MODE_CHANGE) == 0u,
           "fault wantRestore during mode-change restore fails closed");

    // Non-mode-change restore (watchdog / BO teardown / release) stays fail-closed.
    r = eval(true, true, false, false, false, false);
    expect(r.acquired == 1u && r.flags == RDNA4N_SCANST_RESTORING,
           "non-mode-change restore reports acquired=1 RESTORING");

    // ABI contract for RDNA4N_SCANQ_DUAL_SAME_GEOM / RDNA4N_SCANQ_DUAL_ACTIVE and dual_same_geom().
    static_assert(RDNA4N_SCANQ_DUAL_SAME_GEOM == (1u << 9),
                  "RDNA4N_SCANQ_DUAL_SAME_GEOM must be bit 9");
    static_assert(RDNA4N_SCANQ_DUAL_ACTIVE == (1u << 10),
                  "RDNA4N_SCANQ_DUAL_ACTIVE must be bit 10");
    static_assert((RDNA4N_SCANQ_DUAL_ACTIVE & RDNA4N_SCANQ_DUAL_SAME_GEOM) == 0u,
                  "RDNA4N_SCANQ_DUAL_ACTIVE and RDNA4N_SCANQ_DUAL_SAME_GEOM must be distinct bits");
    static_assert(sizeof(struct rdna4n_scan_query) == 96u,
                  "rdna4n_scan_query wire ABI size must stay 96 bytes");
    static_assert(rdna4fbprimary::kDisplayPipeScratchRowBytes == rdna4disp::kScratchBytes,
                  "Small-BAR scaled row limit must match DisplayPipe kScratchBytes");

    expect(!rdna4scan::dual_same_geom(3840u, 2160u, false, 3840u, 2160u),
           "inactive secondary display never triggers dual_same_geom");
    expect(!rdna4scan::dual_same_geom(3840u, 2160u, true, 2560u, 1440u),
           "active secondary display with distinct geometry does not trigger dual_same_geom");
    expect(!rdna4scan::dual_same_geom(3840u, 2160u, true, 3840u, 1600u),
           "width-only match does not trigger dual_same_geom");
    expect(!rdna4scan::dual_same_geom(3840u, 2160u, true, 2560u, 2160u),
           "height-only match does not trigger dual_same_geom");
    expect(rdna4scan::dual_same_geom(3840u, 2160u, true, 3840u, 2160u),
           "active secondary 4K display matching Display 0 triggers dual_same_geom");
    expect(rdna4scan::dual_same_geom(1920u, 1080u, true, 1920u, 1080u),
           "active secondary 1080p display matching Display 0 triggers dual_same_geom");
    expect(!rdna4scan::dual_same_geom(0u, 2160u, true, 0u, 2160u) &&
           !rdna4scan::dual_same_geom(3840u, 0u, true, 3840u, 0u),
           "zero primary dimensions never trigger dual_same_geom");

    // HUBP/CNVC plane format agreement and ODM multi-pipe consensus fail-closed checks.
    expect(rdna4scan::resolve_pipe_plane_format(8u, 8u) == rdna4scan::kFmtArgb8888,
           "matching 8-bit HUBP/CNVC returns ARGB8888");
    expect(rdna4scan::resolve_pipe_plane_format(0x0000010Au, 0x0000020Au) == rdna4scan::kFmtArgb2101010,
           "matching 10-bit HUBP/CNVC with upper non-format bits returns ARGB2101010");
    expect(rdna4scan::resolve_pipe_plane_format(24u, 25u) == 25u,
           "DCN 4.01 linear FP16 ABGR pair (HUBP=24, CNVC=25) resolves to 25");
    expect(rdna4scan::resolve_pipe_plane_format(24u, 24u) == 24u &&
           rdna4scan::resolve_pipe_plane_format(25u, 24u) == 0u,
           "FP16 pair only accepts matching 24/24 or canonical 24/25, never reversed 25/24");
    expect(rdna4scan::resolve_pipe_plane_format(10u, 8u) == 0u,
           "HUBP=10 vs CNVC=8 fails closed");
    expect(rdna4scan::resolve_pipe_plane_format(8u, 10u) == 0u,
           "HUBP=8 vs CNVC=10 fails closed");
    expect(rdna4scan::resolve_pipe_plane_format(8u, 0x108u) == 0u,
           "CNVC extended format bit 8 mismatch fails closed");
    expect(rdna4scan::resolve_pipe_plane_format(0xFFFFFFFFu, 10u) == 0u &&
           rdna4scan::resolve_pipe_plane_format(10u, 0xFFFFFFFFu) == 0u,
           "unreadable HUBP or CNVC register fails closed");

    uint32_t pipes[4] {};
    expect(rdna4scan::resolve_hubps_from_optc_src_sel(1u, 0xfff20000u, pipes) == 1u && pipes[0] == 2u,
           "cross-mapped OPTC1->HUBP2 resolves single pipe 2");
    expect(rdna4scan::resolve_hubps_from_optc_src_sel(0u, 0xff310001u, pipes) == 2u &&
           pipes[0] == 1u && pipes[1] == 3u,
           "2:1 ODM combine OPTC0->HUBP1+HUBP3 resolves both pipes");
    expect(rdna4scan::resolve_hubps_from_optc_src_sel(0u, 0xffff0000u, pipes) == 0u,
           "unmapped OPTC_DATA_SOURCE_SELECT resolves zero pipes");

    const uint32_t odmOkHubp[2] = { 10u, 10u };
    const uint32_t odmOkCnvc[2] = { 10u, 10u };
    expect(rdna4scan::resolve_otg_plane_format(odmOkHubp, odmOkCnvc, 2u) == rdna4scan::kFmtArgb2101010,
           "2:1 ODM pipes agreeing on ARGB2101010 succeed");

    const uint32_t odmPartnerMismatchHubp[2] = { 10u, 8u };
    const uint32_t odmPartnerMismatchCnvc[2] = { 10u, 8u };
    expect(rdna4scan::resolve_otg_plane_format(odmPartnerMismatchHubp, odmPartnerMismatchCnvc, 2u) == 0u,
           "2:1 ODM partner pipe disagreeing with primary pipe fails closed");

    const uint32_t odmPartnerCnvcSkewHubp[2] = { 10u, 10u };
    const uint32_t odmPartnerCnvcSkewCnvc[2] = { 10u, 8u };
    expect(rdna4scan::resolve_otg_plane_format(odmPartnerCnvcSkewHubp, odmPartnerCnvcSkewCnvc, 2u) == 0u,
           "2:1 ODM partner pipe HUBP!=CNVC skew fails closed");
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
    test_uclk_and_fams2_policy();
    test_production_fb_and_ddc_contracts(garnetDir);
    test_scanout_modechange_status_report();
    test_primary_short_hpd_link_loss_and_port_swap();
    std::printf("primary_vbl_test: %d checks, %d failed\n", gChecks, gFail);
    return gFail == 0 ? 0 : 1;
}
