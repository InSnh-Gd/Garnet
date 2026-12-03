// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host regression suite for SMU DALSMC mailbox policy, DFS clock
// decoding, guarded display-clock experiment steps, clock-hold transitions,
// clock snapshot queries, and FAMS2/SubVP CAB commands.

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <string>
#include <vector>

#include <kern/thread.h>
#include <libkern/OSAtomic.h>

#include "GarnetNativeABI.h"
#include "amdgpu_smu.h"
#include "native_s1b.h"
#include "smu_dal.h"
#include "smu_dal_pure.h"
#include "../src/dcn/dcn.hpp"

int gDalShimLockCount = 0;
int gDalShimLockAllocFail = 0;

namespace {

using namespace rdna4dal;

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *msg) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", msg);
        }
    }
};

struct VirtualPmfw {
    static constexpr std::size_t kRegWords = 0x20000u;

    uint32_t regs[kRegWords]{};
    uint32_t smu_ver = 0x00500A00u;
    uint32_t if_ver = 1u;
    uint32_t hdr_ver = 0x2Eu;
    uint32_t pll_req = 0x2Du;
    uint32_t disp_did = 0x41u;
    uint32_t dpp_did = 0x41u;
    uint32_t umc_channels = 8u;
    uint32_t uclk_cap_mhz = 450u;
    uint32_t dpm_disp[5] = {273u, 300u, 400u, 540u, 600u};
    uint32_t dpm_dpp[5] = {273u, 300u, 400u, 540u, 600u};
    uint32_t hardmin_disp = 273u;
    uint32_t hardmin_dpp = 273u;
    uint32_t cab_last_param = 0u;
    uint32_t uclk_allow_last = 0u;
    uint32_t drr_last = 0u;
    uint32_t wait_dmcub_last = 0u;
    uint32_t hm15_polls_left = 0u;
    uint32_t ppsmc_pending_msg = 0u;
    uint64_t ppsmc_ready_ns = 0ull;
    uint32_t ppsmc_allow_delay_ms = 0u;
    uint32_t ppsmc_allow_count = 0u;
    uint32_t ppsmc_disallow_count = 0u;
    bool ppsmc_fail_disallow = false;

    bool lit = true;
    bool acquired = false;
    bool frame_fail = false;
    bool hang_mailbox = false;
    bool reject_hardmin = false;
    bool freeze_clocks = false;
    bool stall_frames = false;
    bool at_interrupt = false;
    bool boot_present = true;
    uint32_t boot_level = 4u;
    uint32_t snapshot_opt_in = 1u;

    uint64_t now_ns = 1000000000ull;
    uint64_t last_frame_ns = 1000000000ull;
    double frame_acc = 1000.0;

    amdgpu::DeviceContext dev{};
    amdgpu::NativeS1bState s1b{};
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

    uint32_t mhz_to_did(uint32_t mhz) const {
        const uint32_t vco = vco_khz(pll_req);
        const uint32_t target_khz = mhz * 1000u;
        uint32_t best = 0x41u;
        uint32_t best_diff = 0xFFFFFFFFu;
        for (uint32_t d = 0x08u; d <= 0x7Eu; ++d) {
            const uint32_t khz = did_khz(vco, d);
            const uint32_t diff = (khz >= target_khz) ? (khz - target_khz) : (target_khz - khz);
            if (diff < best_diff) {
                best_diff = diff;
                best = d;
            }
        }
        return best;
    }

    void sync_clock_regs() {
        regs[kRegPllReq] = pll_req;
        regs[kRegDfs0] = disp_did;
        regs[kRegDfs1] = dpp_did;
        regs[kRegDpRefDfs] = 0x1Eu;
        regs[kRegDentist] = (disp_did & 0x7Fu) | ((disp_did & 0x7Fu) << 8) |
                            ((dpp_did & 0x7Fu) << 24) | kDentistChgDone;
    }

    void reset(uint32_t level, bool has_arg = true) {
        std::memset(regs, 0, sizeof(regs));
        pll_req = 0x2Du;
        disp_did = mhz_to_did(273u);
        dpp_did = mhz_to_did(273u);
        hardmin_disp = 273u;
        hardmin_dpp = 273u;
        cab_last_param = 0u;
        uclk_allow_last = 0u;
        drr_last = 0u;
        wait_dmcub_last = 0u;
        hm15_polls_left = 0u;
        ppsmc_pending_msg = 0u;
        ppsmc_ready_ns = 0ull;
        ppsmc_allow_delay_ms = 0u;
        ppsmc_allow_count = 0u;
        ppsmc_disallow_count = 0u;
        ppsmc_fail_disallow = false;

        lit = true;
        acquired = false;
        frame_fail = false;
        hang_mailbox = false;
        reject_hardmin = false;
        freeze_clocks = false;
        stall_frames = false;
        at_interrupt = false;
        boot_present = has_arg;
        boot_level = level;
        snapshot_opt_in = 1u;

        now_ns = 1000000000ull;
        last_frame_ns = now_ns;
        frame_acc = 1000.0;
        regs[kRegResp] = kRespOk;
        sync_clock_regs();

        dev = amdgpu::DeviceContext{};
        dev.rmmio = regs;
        dev.rmmioSize = sizeof(regs);
        dev.smuOnline = true;
        dev.ip.setBase(amdgpu::IPBlock::MP1, 1, 0x16200u);
        dev.ip.setVersion(amdgpu::IPBlock::GC, amdgpu::IPVersion{12, 0, 0});

        s1b = amdgpu::NativeS1bState{};
        s1b.gate = rdna4native::kGateOn;
        s1b.positivePass = true;
    }

    void advance_frames() {
        if (stall_frames) {
            last_frame_ns = now_ns;
            return;
        }
        const uint64_t dt = now_ns - last_frame_ns;
        frame_acc += (static_cast<double>(dt) / 1e9) * 60.0;
        last_frame_ns = now_ns;
    }

    void service_ppsmc_mailbox() {
        const uint32_t msgReg  = 0x16200u + amdgpu::MP1Regs::C2PMSG_66;
        const uint32_t respReg = 0x16200u + amdgpu::MP1Regs::C2PMSG_90;
        if (regs[respReg] != 0u || regs[msgReg] == 0u) {
            return;
        }
        if (ppsmc_pending_msg == 0u) {
            ppsmc_pending_msg = regs[msgReg];
            const uint64_t delayMs = (ppsmc_pending_msg == amdgpu::PPSMC::AllowGfxOff)
                                         ? ppsmc_allow_delay_ms
                                         : 0u;
            ppsmc_ready_ns = now_ns + delayMs * 1000000ull;
        }
        if (now_ns < ppsmc_ready_ns) {
            return;
        }
        const uint32_t msg = ppsmc_pending_msg;
        ppsmc_pending_msg = 0u;
        regs[msgReg] = 0u;
        if (msg == amdgpu::PPSMC::AllowGfxOff) {
            ++ppsmc_allow_count;
            regs[respReg] = amdgpu::SMUResp::OK;
        } else if (msg == amdgpu::PPSMC::DisallowGfxOff) {
            ++ppsmc_disallow_count;
            regs[respReg] = ppsmc_fail_disallow ? amdgpu::SMUResp::Failed : amdgpu::SMUResp::OK;
        } else {
            regs[respReg] = amdgpu::SMUResp::OK;
        }
    }

    void service_mailbox() {
        service_ppsmc_mailbox();
        if (regs[kRegResp] != 0u || regs[kRegMsg] == 0u) {
            return;
        }
        if (hang_mailbox) {
            return;
        }
        const uint32_t msg = regs[kRegMsg];
        const uint32_t arg = regs[kRegArg];
        regs[kRegMsg] = 0u;

        switch (msg) {
        case kMsgGetSmuVersion:
            regs[kRegArg] = smu_ver;
            regs[kRegResp] = kRespOk;
            break;
        case kMsgGetDriverIfVersion:
            regs[kRegArg] = if_ver;
            regs[kRegResp] = kRespOk;
            break;
        case kMsgGetMsgHeaderVersion:
            regs[kRegArg] = hdr_ver;
            regs[kRegResp] = kRespOk;
            break;
        case kMsgGetNumUmcChannels:
            regs[kRegArg] = umc_channels;
            regs[kRegResp] = kRespOk;
            break;
        case kMsgGetDcModeMaxDpmFreq: {
            const uint32_t clk = arg >> 16;
            regs[kRegArg] = (clk == kClkUclk) ? uclk_cap_mhz : 600u;
            regs[kRegResp] = kRespOk;
            break;
        }
        case kMsgGetDpmFreqByIndex: {
            const uint32_t clk = arg >> 16;
            const uint32_t idx = arg & 0xFFFFu;
            if (idx == kIndexAll) {
                regs[kRegArg] = 5u;
            } else if (idx < 5u) {
                regs[kRegArg] = (clk == kClkDppclk) ? dpm_dpp[idx] : dpm_disp[idx];
            } else {
                regs[kRegArg] = 0u;
            }
            regs[kRegResp] = kRespOk;
            break;
        }
        case kMsgSetHardMinByFreq: {
            if (reject_hardmin) {
                regs[kRegResp] = kRespRejectedPrereq;
                break;
            }
            const uint32_t clk = arg >> 16;
            const uint32_t mhz = arg & 0xFFFFu;
            if (!freeze_clocks) {
                if (clk == kClkDispclk) {
                    hardmin_disp = mhz;
                    disp_did = mhz_to_did(mhz);
                } else if (clk == kClkDppclk) {
                    hardmin_dpp = mhz;
                    dpp_did = mhz_to_did(mhz);
                }
                sync_clock_regs();
            }
            hm15_polls_left = 1u;
            regs[kRegArg] = mhz;
            regs[kRegResp] = kRespOk;
            break;
        }
        case kMsgReturnHardMinStatus:
            if (hm15_polls_left > 0u) {
                --hm15_polls_left;
                regs[kRegArg] = 0u;
            } else {
                regs[kRegArg] = (1u << kClkDispclk) | (1u << kClkDppclk);
            }
            regs[kRegResp] = kRespOk;
            break;
        case kMsgSetCabForUclkPstate:
            cab_last_param = arg;
            regs[kRegResp] = kRespOk;
            break;
        case kMsgSetUclkPstateAllow:
            uclk_allow_last = arg;
            regs[kRegResp] = kRespOk;
            break;
        case kMsgIndicateDrrStatus:
            drr_last = arg;
            regs[kRegResp] = kRespOk;
            break;
        case kMsgSetAlwaysWaitDmcubResp:
            wait_dmcub_last = arg;
            regs[kRegResp] = kRespOk;
            break;
        default:
            regs[kRegResp] = kRespUnknownCmd;
            break;
        }
    }
};

VirtualPmfw gPmfw;
bool gTrialBusy = false;

}  // namespace

extern "C" void dalshim_sleep(unsigned ms) {
    pthread_mutex_lock(&gPmfw.mu);
    gPmfw.now_ns += static_cast<uint64_t>(ms) * 1000000ull;
    gPmfw.advance_frames();
    gPmfw.service_mailbox();
    pthread_mutex_unlock(&gPmfw.mu);
}

extern "C" void clock_get_uptime(uint64_t *ticks_out) {
    pthread_mutex_lock(&gPmfw.mu);
    gPmfw.now_ns += 1000ull;
    gPmfw.service_mailbox();
    *ticks_out = gPmfw.now_ns;
    pthread_mutex_unlock(&gPmfw.mu);
}

extern "C" void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns_out) {
    *ns_out = ticks;
}

extern "C" thread_t current_thread(void) {
    return reinterpret_cast<thread_t>(static_cast<uintptr_t>(pthread_self()));
}

extern "C" int ml_at_interrupt_context() {
    return gPmfw.at_interrupt ? 1 : 0;
}

extern "C" bool OSCompareAndSwap(UInt32 expected, UInt32 desired, volatile UInt32 *target) {
    return __sync_bool_compare_and_swap(target, expected, desired);
}

extern "C" bool OSCompareAndSwapPtr(void *expected, void *desired, void *volatile *target) {
    return __sync_bool_compare_and_swap(target, expected, desired);
}

extern "C" bool PE_parse_boot_argn(const char *name, void *out, int sz) {
    if (sz != 4) return false;
    if (std::strcmp(name, "garnet-dmcub-fw") == 0) {
        std::memcpy(out, &gPmfw.snapshot_opt_in, 4);
        return true;
    }
    if (std::strcmp(name, "garnet-dalsmc") == 0 && gPmfw.boot_present) {
        std::memcpy(out, &gPmfw.boot_level, 4);
        return true;
    }
    return false;
}

namespace amdgpu {
void rdna4_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_end(ap);
    (void)fmt;
}
const NativeS1bState &native_s1b_state() { return gPmfw.s1b; }
}  // namespace amdgpu

namespace rdna4dcn {
uint32_t scanStatus(struct rdna4n_scan_status *out) {
    if (gPmfw.frame_fail) return 0xe00002d8u;
    pthread_mutex_lock(&gPmfw.mu);
    gPmfw.now_ns += 1000ull;
    gPmfw.advance_frames();
    std::memset(out, 0, sizeof(*out));
    out->frame_count = static_cast<uint64_t>(gPmfw.frame_acc);
    pthread_mutex_unlock(&gPmfw.mu);
    return 0u;
}

bool modeTrialBusy() { return gTrialBusy; }

uint32_t scanQuery(struct rdna4n_scan_query *out) {
    std::memset(out, 0, sizeof(*out));
    out->flags = (gPmfw.lit ? RDNA4N_SCANQ_LIT : 0u) |
                 (gPmfw.acquired ? RDNA4N_SCANQ_ACQUIRED : 0u);
    return 0u;
}
}  // namespace rdna4dcn

namespace {

void test_pure_decoders_and_allowlist(Suite &s) {
    // DFS divider curve & VCO calculation
    s.check(did_divider(0x04u) == 8u, "did < 0x08 clamps to 8");
    s.check(did_divider(0x20u) == 0x20u, "did in 0x08..0x3F is linear");
    s.check(did_divider(0x41u) == 66u, "did 0x41 maps to divider 66");
    s.check(did_divider(0x61u) == 132u, "did 0x61 maps to divider 132");
    s.check(did_divider(0x7Fu) == 512u, "did 0x7F maps to 512");

    const uint32_t vco = vco_khz(0x2Du);
    s.check(vco == 4500000u, "PLL 0x2D decodes to 4.5 GHz VCO");
    const uint32_t dent = 0x41u | (0x41u << 8) | (0x41u << 24) | kDentistChgDone;
    const Decoded dec = decode_clocks(0x2Du, 0x41u, 0x41u, dent);
    s.check(dec.ok && dec.dentAgree && dec.chgDone && dec.dispKhz == did_khz(vco, 0x41u),
            "decode_clocks agrees with DENTIST and CHG_DONE");
    s.check(!decode_clocks(0xFFFFFFFFu, 0x41u, 0x41u, dent).ok, "all-1s PLL rejected");

    // Allowlist bounds across levels 1..4
    s.check(allow_check(0u, kMsgGetSmuVersion, 0u, 600u, 600u) == kRefLevel, "level 0 refused");
    s.check(allow_check(1u, kMsgGetSmuVersion, 0u, 600u, 600u) == kAllow, "level 1 allows read-only SMU version");
    s.check(allow_check(1u, kMsgSetHardMinByFreq, param_hardmin(kClkDispclk, 300u), 600u, 600u) == kRefLevel,
            "level 1 refuses SetHardMinByFreq");
    s.check(allow_check(2u, kMsgSetHardMinByFreq, param_hardmin(kClkDispclk, 90u), 600u, 600u) == kRefLow,
            "hardmin < 100 MHz refused");
    s.check(allow_check(2u, kMsgSetHardMinByFreq, param_hardmin(kClkDispclk, 400u), 600u, 600u) == kRefCap,
            "level 2 caps hardmin at 320 MHz");
    s.check(allow_check(4u, kMsgSetHardMinByFreq, param_hardmin(kClkDispclk, 530u), 0u, 600u) == kRefNoMax,
            "zero recorded max refused");
    s.check(allow_check(4u, kMsgSetHardMinByFreq, param_hardmin(kClkDispclk, 550u), 540u, 600u) == kRefAboveMax,
            "hardmin above recorded max refused");
    s.check(allow_check(4u, kMsgSetHardMinByFreq, param_hardmin(kClkDispclk, 530u), 600u, 600u) == kAllow,
            "level 4 allows 530 MHz within 600 MHz max");
    s.check(allow_check(4u, kMsgSetHardMinByFreq, param_hardmin(kClkUclk, 300u), 600u, 600u) == kRefClk,
            "non-display clock refused on hardmin");

    // CAB ways encoding
    s.check(valid_cab_ways(0u) && valid_cab_ways(16u) && !valid_cab_ways(17u), "CAB ways range 0..16");
    s.check(param_cab_for_uclk(0u) == 0u && param_cab_for_uclk(4u) == ((4u << 1) | 1u), "CAB parameter encoding");

    // Hold state transitions
    s.check(hold_next(kHsIdle, kEvRaise) == kHsRaising, "Idle -> Raising");
    s.check(hold_next(kHsRaising, kEvHeld) == kHsHeld, "Raising -> Held");
    s.check(hold_next(kHsHeld, kEvRelease) == kHsReleasing, "Held -> Releasing");
    s.check(hold_next(kHsReleasing, kEvReleased) == kHsReleased, "Releasing -> Released");
    s.check(hold_next(kHsIdle, kEvReleased) == kHsInvalid, "invalid hold transition rejected");
}

void test_dal_steps_hold_and_fams2(Suite &s) {
    gPmfw.reset(4u, true);

    // 1. Step E1b populates DPM tables and enables subsequent steps
    rdna4n_dal_result res{};
    IOReturn rc = amdgpu::dal_run_step(gPmfw.dev, kE1b, &res);
    s.check(rc == kIOReturnSuccess && res.verdict == kPass, "E1b passes and discovers DPM limits");
    s.check(res.dpm_count[0] == 5u && res.dpm_count[1] == 5u, "E1b records 5 DPM levels for DISPCLK and DPPCLK");

    // 2. Step E2 raises DISPCLK, dwells, and restores cleanly
    std::memset(&res, 0, sizeof(res));
    rc = amdgpu::dal_run_step(gPmfw.dev, kE2, &res);
    s.check(rc == kIOReturnSuccess && res.verdict == kPass, "E2 passes on healthy PMFW");

    // 3. Clock hold raise & release against live smu_dal.cpp
    s.check(amdgpu::dal_hold_pre() == kHpOk, "hold precondition met after E1b");
    HoldRep rep{};
    Decoded after{};
    uint32_t hrc = amdgpu::dal_hold_raise(gPmfw.dev, 500000u, 500000u, &rep, &after);
    s.check(hrc == kHrOk && amdgpu::dal_hold_state() == kHsHeld, "dal_hold_raise enters Held state");
    s.check(after.ok && after.dispKhz >= 500000u && after.dppKhz >= 500000u, "held clocks meet target kHz");

    HoldRep rel_rep{};
    uint32_t rrc = amdgpu::dal_hold_release(gPmfw.dev, false, &rel_rep);
    s.check(rrc == kRlOk && amdgpu::dal_hold_state() == kHsReleased, "dal_hold_release enters Released state");

    // 4. Clock snapshot query
    ClockSnapshot snap{};
    const uint32_t timer_reg = 0x34c0u + kDchubTimerOffset;
    gPmfw.regs[timer_reg] = kDchubTimerEnable;
    rc = amdgpu::smu_dal_query_clock_snapshot(gPmfw.dev, timer_reg, snap);
    s.check(rc == kIOReturnSuccess && snap.umcChannels == 8u, "clock snapshot succeeds with 8 UMC channels");
    s.check(snap.references.dchubTimer == kDchubTimerEnable && snap.uclk.dcMaxKHz == 450000u,
            "snapshot captures timer enable and UCLK cap");

    // 5. FAMS2 SubVP CAB arm & disarm
    rc = amdgpu::smu_dal_arm_fams2_subvp(gPmfw.dev, 4u);
    s.check(rc == kIOReturnSuccess && gPmfw.cab_last_param == param_cab_for_uclk(4u),
            "arm_fams2_subvp programs CAB ways");
    rc = amdgpu::smu_dal_disarm_fams2_subvp(gPmfw.dev, true);
    s.check(rc == kIOReturnSuccess && gPmfw.cab_last_param == 0u, "disarm_fams2_subvp clears CAB ways");

    // 6. Interrupt-context safety: snapshot and FAMS2 CAB refuse to touch mailbox in IRQ context
    gPmfw.at_interrupt = true;
    ClockSnapshot irq_snap{};
    rc = amdgpu::smu_dal_query_clock_snapshot(gPmfw.dev, timer_reg, irq_snap);
    s.check(rc == kIOReturnNotPermitted, "clock snapshot refuses interrupt context");
    rc = amdgpu::smu_dal_arm_fams2_subvp(gPmfw.dev, 4u);
    s.check(rc == kIOReturnNotPermitted, "arm_fams2_subvp refuses interrupt context");
    gPmfw.at_interrupt = false;
}

void test_gfxoff_breaker_and_scoped_guard(Suite &s) {
    gPmfw.reset(4u, true);

    amdgpu::SMUContext smu {};
    bool armed = false;
    s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smu, /*present=*/true, /*value=*/1u, &armed) == kIOReturnSuccess &&
            armed, "gfx_off_boot_init arms with garnet-gfxoff=1");
    // Disable hysteresis so ScopedGfxOffGuard release synchronously triggers SendAllow.
    smu.gfxoff.hysteresis_enabled = false;
    smu.gfxoff.pending_allow      = false;

    struct TelemLog {
        uint32_t calls = 0u;
        amdgpu::GfxOffTelemetry last {};
    } tlog {};
    amdgpu::gfx_off_set_telemetry_cb(
        [](void *ctx, const amdgpu::GfxOffTelemetry &snap) {
            auto *log = static_cast<TelemLog *>(ctx);
            ++log->calls;
            log->last = snap;
        },
        &tlog);

    // 1. Fast AllowGfxOff (10 ms) does not trip late counter or fire late telemetry.
    gPmfw.ppsmc_allow_delay_ms = 10u;
    {
        amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
        s.check(g.ok(), "ScopedGfxOffGuard acquires cleanly while awake");
    }
    s.check(gPmfw.ppsmc_allow_count == 1u && smu.gfxoff.late_allow_count == 0u &&
            !smu.gfxoff.late_disabled && tlog.calls == 0u,
            "fast AllowGfxOff (10 ms) stays under 500 ms threshold");

    // 2. Three slow AllowGfxOff replies (> 500 ms) trip boot-lifetime circuit breaker.
    gPmfw.ppsmc_allow_delay_ms = 550u;
    for (uint32_t strike = 1u; strike <= 3u; ++strike) {
        {
            amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
            s.check(g.ok(), "ScopedGfxOffGuard acquires before slow AllowGfxOff strike");
        }
        s.check(smu.gfxoff.late_allow_count == strike && tlog.calls == strike,
                "slow AllowGfxOff (> 500 ms) increments late counter and emits telemetry");
        if (strike < 3u) {
            s.check(!smu.gfxoff.late_disabled && smu.gfxoff.hw_enabled,
                    "strikes 1..2 keep GFXOFF armed until 3rd strike");
        }
    }
    s.check(smu.gfxoff.late_disabled && !smu.gfxoff.hw_enabled && smu.gfxoff.hw_disallowed &&
            !smu.gfxoff.faulted && tlog.last.lateDisabled && tlog.last.lateAllowCount == 3u &&
            tlog.last.maxAllowUs >= 550000ull &&
            std::strcmp(tlog.last.disabledReason, "late-allow-breaker") == 0,
            "3rd slow AllowGfxOff latches late_disabled, disallows GFXOFF, and publishes reason");

    // 3. Subsequent ScopedGfxOffGuard succeeds with zero further AllowGfxOff traffic.
    const uint32_t allowsAfterTrip = gPmfw.ppsmc_allow_count;
    {
        amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
        s.check(g.ok(), "post-breaker ScopedGfxOffGuard succeeds with GC kept awake");
    }
    s.check(gPmfw.ppsmc_allow_count == allowsAfterTrip,
            "post-breaker guard release never sends AllowGfxOff again");

    // 4. Simulated S3 re-init on same boot preserves late_disabled latch permanently.
    bool rearmed = true;
    s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smu, true, 1u, &rearmed) == kIOReturnSuccess &&
            !rearmed && smu.gfxoff.late_disabled && smu.gfxoff.late_allow_count == 3u,
            "late-AllowGfxOff breaker stays latched disabled across S3 re-init");

    // 5. ScopedGfxOffGuard fail-closed across S3 power events and failed DisallowGfxOff.
    amdgpu::SMUContext smu2 {};
    armed = false;
    s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smu2, true, 1u, &armed) == kIOReturnSuccess && armed,
            "fresh SMUContext arms for S3/fail-closed checks");
    smu2.gfxoff.hysteresis_enabled = false;
    smu2.gfxoff.pending_allow      = false;

    // Inactive conditional guard (MMHUB path) succeeds even while quarantined.
    s.check(amdgpu::gfx_off_power_event(gPmfw.dev, smu2, amdgpu::GfxOffPowerEvent::WillSleep) == kIOReturnSuccess,
            "WillSleep power event succeeds");
    {
        amdgpu::ScopedGfxOffGuard inactive(gPmfw.dev, false);
        amdgpu::ScopedGfxOffGuard active(gPmfw.dev, true);
        s.check(inactive.ok() && !active.ok() && active.status() == kIOReturnNotReady,
                "WillSleep blocks active ScopedGfxOffGuard fail-closed while inactive MMHUB guard passes");
    }
    s.check(amdgpu::gfx_off_power_event(gPmfw.dev, smu2, amdgpu::GfxOffPowerEvent::WillNotSleep) == kIOReturnSuccess,
            "WillNotSleep unwinds sleep quarantine");
    {
        amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
        s.check(g.ok(), "ScopedGfxOffGuard recovers after WillNotSleep");
    }
    s.check(amdgpu::gfx_off_power_event(gPmfw.dev, smu2, amdgpu::GfxOffPowerEvent::WillSleep) == kIOReturnSuccess &&
            amdgpu::gfx_off_power_event(gPmfw.dev, smu2, amdgpu::GfxOffPowerEvent::WillPowerOn) == kIOReturnSuccess &&
            amdgpu::gfx_off_power_event(gPmfw.dev, smu2, amdgpu::GfxOffPowerEvent::HasPoweredOn) == kIOReturnSuccess &&
            smu2.displayWakePhase == 3u,
            "WillSleep -> WillPowerOn -> HasPoweredOn advances displayWakePhase to 3");
    {
        amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
        s.check(!g.ok() && g.status() == kIOReturnNotReady,
                "ScopedGfxOffGuard fails closed until gfx_off_s3_reset verifies wake");
    }
    amdgpu::gfx_off_s3_reset(gPmfw.dev, smu2);
    {
        amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
        s.check(g.ok(), "ScopedGfxOffGuard succeeds after gfx_off_s3_reset");
    }

    // Failed DisallowGfxOff latches faulted and fails closed on ScopedGfxOffGuard.
    gPmfw.ppsmc_allow_delay_ms = 0u;
    s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smu2, true, 1u, &armed) == kIOReturnSuccess && armed,
            "re-arm smu2 for DisallowGfxOff failure check");
    smu2.gfxoff.hysteresis_enabled = false;
    smu2.gfxoff.pending_allow      = false;
    { amdgpu::ScopedGfxOffGuard g(gPmfw.dev); s.check(g.ok(), "acquire before AllowGfxOff"); }
    gPmfw.ppsmc_fail_disallow = true;
    {
        amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
        s.check(!g.ok() && smu2.gfxoff.faulted,
                "failed DisallowGfxOff makes ScopedGfxOffGuard fail closed and latches faulted");
    }
    amdgpu::GfxOffTelemetry snap {};
    s.check(amdgpu::gfx_off_telemetry_snapshot(smu2, &snap) && snap.faulted &&
            std::strcmp(snap.disabledReason, "disallow-fault") == 0,
            "telemetry snapshot reports disallow-fault reason");

    amdgpu::gfx_off_set_telemetry_cb(nullptr, nullptr);
    (void)amdgpu::gfx_off_teardown(gPmfw.dev, smu2);
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_pure_decoders_and_allowlist(s);
    test_dal_steps_hold_and_fams2(s);
    test_gfxoff_breaker_and_scoped_guard(s);
    std::printf("native_s2_dal_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
