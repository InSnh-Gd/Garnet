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
#include <sched.h>
#include <string>
#include <vector>

#include <kern/thread.h>
#include <libkern/OSAtomic.h>

#include "GarnetNativeABI.h"
#include "amdgpu_smu.h"
#include "mes_umq_pure.h"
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
    std::vector<uint32_t> hardmin_clk_order{};
    uint32_t cab_last_param = 0u;
    uint32_t uclk_allow_last = 0u;
    uint32_t drr_last = 0u;
    uint32_t wait_dmcub_last = 0u;
    uint32_t hm15_polls_left = 0u;
    uint32_t ppsmc_pending_msg = 0u;
    uint64_t ppsmc_ready_ns = 0ull;
    uint32_t ppsmc_allow_delay_ms = 0u;
    uint32_t ppsmc_delay_us = 0u;
    uint32_t ppsmc_delay_calls = 0u;
    uint32_t ppsmc_sleep_calls = 0u;
    uint32_t ppsmc_allow_count = 0u;
    uint32_t ppsmc_disallow_count = 0u;
    uint32_t ppsmc_driver_if_ver = 0x33u;
    bool ppsmc_fail_disallow = false;
    bool ppsmc_fail_next_transfer = false;
    std::vector<uint32_t> ppsmc_msg_log{};
    void (*ppsmc_msg_hook)(void *, uint32_t) = nullptr;
    void *ppsmc_msg_hook_ctx = nullptr;

    bool lit = true;
    bool acquired = false;
    bool frame_fail = false;
    bool hang_mailbox = false;
    bool hang_hm_status = false;
    bool reject_hardmin = false;
    bool freeze_clocks = false;
    bool stall_frames = false;
    bool at_interrupt = false;
    bool boot_present = true;
    bool lower_boot_present = false;
    uint32_t lower_boot_val = 1u;
    uint32_t dal_busy_rejects_left = 0u;
    uint32_t dal_pre_drain_polls_left = 0u;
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
        hardmin_clk_order.clear();
        cab_last_param = 0u;
        uclk_allow_last = 0u;
        drr_last = 0u;
        wait_dmcub_last = 0u;
        hm15_polls_left = 0u;
        ppsmc_pending_msg = 0u;
        ppsmc_ready_ns = 0ull;
        ppsmc_allow_delay_ms = 0u;
        ppsmc_delay_us = 0u;
        ppsmc_delay_calls = 0u;
        ppsmc_sleep_calls = 0u;
        ppsmc_allow_count = 0u;
        ppsmc_disallow_count = 0u;
        ppsmc_driver_if_ver = 0x33u;
        ppsmc_fail_disallow = false;
        ppsmc_fail_next_transfer = false;
        ppsmc_msg_log.clear();
        ppsmc_msg_hook = nullptr;
        ppsmc_msg_hook_ctx = nullptr;

        lit = true;
        acquired = false;
        frame_fail = false;
        hang_mailbox = false;
        hang_hm_status = false;
        reject_hardmin = false;
        freeze_clocks = false;
        stall_frames = false;
        at_interrupt = false;
        boot_present = has_arg;
        lower_boot_present = false;
        lower_boot_val = 1u;
        dal_busy_rejects_left = 0u;
        dal_pre_drain_polls_left = 0u;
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
        const uint32_t msgReg   = 0x16200u + amdgpu::MP1Regs::C2PMSG_66;
        const uint32_t paramReg = 0x16200u + amdgpu::MP1Regs::C2PMSG_82;
        const uint32_t respReg  = 0x16200u + amdgpu::MP1Regs::C2PMSG_90;
        if (regs[respReg] != 0u || regs[msgReg] == 0u) {
            return;
        }
        if (ppsmc_pending_msg == 0u) {
            ppsmc_pending_msg = regs[msgReg];
            const uint64_t delayNs = (ppsmc_pending_msg == amdgpu::PPSMC::AllowGfxOff && ppsmc_allow_delay_ms != 0u)
                                         ? (static_cast<uint64_t>(ppsmc_allow_delay_ms) * 1000000ull)
                                         : (static_cast<uint64_t>(ppsmc_delay_us) * 1000ull);
            ppsmc_ready_ns = now_ns + delayNs;
        }
        if (now_ns < ppsmc_ready_ns) {
            return;
        }
        const uint32_t msg = ppsmc_pending_msg;
        ppsmc_pending_msg = 0u;
        regs[msgReg] = 0u;
        ppsmc_msg_log.push_back(msg);
        if (ppsmc_msg_hook) {
            ppsmc_msg_hook(ppsmc_msg_hook_ctx, msg);
        }
        if (msg == amdgpu::PPSMC::AllowGfxOff) {
            ++ppsmc_allow_count;
            regs[respReg] = amdgpu::SMUResp::OK;
        } else if (msg == amdgpu::PPSMC::DisallowGfxOff) {
            ++ppsmc_disallow_count;
            regs[respReg] = ppsmc_fail_disallow ? amdgpu::SMUResp::Failed : amdgpu::SMUResp::OK;
        } else if (msg == amdgpu::PPSMC::TestMessage) {
            regs[paramReg] = regs[paramReg] + 1u;
            regs[respReg] = amdgpu::SMUResp::OK;
        } else if (msg == amdgpu::PPSMC::GetDriverIfVersion) {
            regs[paramReg] = ppsmc_driver_if_ver;
            regs[respReg] = amdgpu::SMUResp::OK;
        } else if (msg == amdgpu::PPSMC::TransferTableSmu2Dram && ppsmc_fail_next_transfer) {
            ppsmc_fail_next_transfer = false;
            regs[respReg] = amdgpu::SMUResp::CmdRejectedPrereq;
        } else {
            regs[respReg] = amdgpu::SMUResp::OK;
        }
    }

    void service_mailbox() {
        service_ppsmc_mailbox();
        if (regs[kRegResp] == 0u && regs[kRegMsg] == 0u && dal_pre_drain_polls_left > 0u) {
            --dal_pre_drain_polls_left;
            if (dal_pre_drain_polls_left == 0u) {
                regs[kRegResp] = kRespOk;
            }
            return;
        }
        if (regs[kRegResp] != 0u || regs[kRegMsg] == 0u) {
            return;
        }
        if (hang_mailbox) {
            return;
        }
        const uint32_t msg = regs[kRegMsg];
        const uint32_t arg = regs[kRegArg];
        if (hang_hm_status && msg == kMsgReturnHardMinStatus) {
            return;
        }
        regs[kRegMsg] = 0u;
        if (dal_busy_rejects_left > 0u) {
            --dal_busy_rejects_left;
            regs[kRegResp] = kRespRejectedBusy;
            return;
        }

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
            hardmin_clk_order.push_back(clk);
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
    ++gPmfw.ppsmc_sleep_calls;
    gPmfw.now_ns += static_cast<uint64_t>(ms) * 1000000ull;
    gPmfw.advance_frames();
    gPmfw.service_mailbox();
    pthread_mutex_unlock(&gPmfw.mu);
}

static void dalshim_delay_impl(unsigned us) {
    pthread_mutex_lock(&gPmfw.mu);
    ++gPmfw.ppsmc_delay_calls;
    gPmfw.now_ns += static_cast<uint64_t>(us) * 1000ull;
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
    if (std::strcmp(name, "garnet-dispclk-lower") == 0 && gPmfw.lower_boot_present) {
        std::memcpy(out, &gPmfw.lower_boot_val, 4);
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
bool dispSamplePrimaryFrameCount(uint32_t *outFrameCount) {
    if (!outFrameCount || gPmfw.frame_fail || !gPmfw.lit) return false;
    pthread_mutex_lock(&gPmfw.mu);
    gPmfw.now_ns += 1000ull;
    gPmfw.advance_frames();
    *outFrameCount = static_cast<uint32_t>(gPmfw.frame_acc);
    pthread_mutex_unlock(&gPmfw.mu);
    return true;
}

bool displayTransitionBusy() { return gTrialBusy; }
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

void test_default_boot_clocks_and_snapshot(Suite &s) {
    // Cold default boot: garnet-dalsmc absent, garnet-dmcub-fw=0, S1b gate OFF, E1b never run.
    gPmfw.reset(0u, false);
    gPmfw.s1b = amdgpu::NativeS1bState{};
    gPmfw.snapshot_opt_in = 0u;
    const uint32_t hiDisp[5] = { 273u, 600u, 1200u, 1600u, 1900u };
    const uint32_t hiDpp[5]  = { 273u, 600u, 1100u, 1500u, 1800u };
    std::memcpy(gPmfw.dpm_disp, hiDisp, sizeof(hiDisp));
    std::memcpy(gPmfw.dpm_dpp, hiDpp, sizeof(hiDpp));

    // 1. Default boot enables DALSMC level 4 without requiring garnet-dalsmc boot-arg.
    s.check(amdgpu::dal_gated_level() == 4u && amdgpu::smu_dal_clocks_enabled(),
            "absent garnet-dalsmc defaults to level 4 and smu_dal_clocks_enabled=true");

    // 2. Auto-probe max display clocks + SetHardMinByFreq for 4K@160 without prior E1b/S1b.
    uint32_t maxDispKhz = 0u, maxDppKhz = 0u;
    IOReturn rc = amdgpu::smu_dal_query_clock_max_khz(gPmfw.dev, kClkDispclk, &maxDispKhz);
    IOReturn rcDpp = amdgpu::smu_dal_query_clock_max_khz(gPmfw.dev, kClkDppclk, &maxDppKhz);
    s.check(rc == kIOReturnSuccess && rcDpp == kIOReturnSuccess &&
            maxDispKhz == 1900000u && maxDppKhz == 1800000u,
            "smu_dal_query_clock_max_khz discovers 1900/1800 MHz DPM maxima on default boot");

    Decoded afterSet{};
    gPmfw.hardmin_clk_order.clear();
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 1480000u, 1450000u, 0u, 0u, &afterSet);
    s.check(rc == kIOReturnSuccess && afterSet.ok &&
            afterSet.dispKhz >= 1480000u && afterSet.dppKhz >= 1450000u &&
            gPmfw.hardmin_disp == 1480u && gPmfw.hardmin_dpp == 1450u,
            "smu_dal_set_display_clocks raises DISPCLK/DPPCLK for 4K@160 on default boot");
    s.check(gPmfw.hardmin_clk_order.size() == 2u &&
            gPmfw.hardmin_clk_order[0] == kClkDispclk &&
            gPmfw.hardmin_clk_order[1] == kClkDppclk,
            "smu_dal_set_display_clocks raises DISPCLK (clk 6) before DPPCLK (clk 7)");

    // 2b. Per-OTG multi-head clock floor: lower-clock OTG0 must never undercut higher-clock OTG2.
    amdgpu::smu_dal_reset_pipe_display_clocks();
    afterSet = Decoded{};
    rc = amdgpu::smu_dal_set_pipe_display_clocks(gPmfw.dev, 2u, 624000u, 612000u, 0u, 0u, &afterSet);
    s.check(rc == kIOReturnSuccess && gPmfw.hardmin_disp == 624u && gPmfw.hardmin_dpp == 612u,
            "smu_dal_set_pipe_display_clocks sets OTG2 4K60 floor (624/612 MHz)");
    afterSet = Decoded{};
    rc = amdgpu::smu_dal_set_pipe_display_clocks(gPmfw.dev, 0u, 309000u, 303000u, 0u, 0u, &afterSet);
    s.check(rc == kIOReturnSuccess && gPmfw.hardmin_disp == 624u && gPmfw.hardmin_dpp == 612u,
            "OTG0 2560x1600 modeset cannot lower SMU hard-min below active OTG2 4K60 floor");
    amdgpu::smu_dal_clear_pipe_display_clocks(2u);
    rc = amdgpu::smu_dal_set_pipe_display_clocks(gPmfw.dev, 0u, 309000u, 303000u, 0u, 0u, &afterSet);
    s.check(rc == kIOReturnSuccess && gPmfw.hardmin_disp == 309u && gPmfw.hardmin_dpp == 303u,
            "clearing OTG2 floor lets OTG0 relax DISPCLK/DPPCLK cleanly");
    amdgpu::smu_dal_reset_pipe_display_clocks();

    // 3. Read-only clock snapshot succeeds without garnet-dmcub-fw=1 whenever SMU is online.
    ClockSnapshot snap{};
    const uint32_t timer_reg = 0x34c0u + kDchubTimerOffset;
    gPmfw.regs[timer_reg] = kDchubTimerEnable;
    rc = amdgpu::smu_dal_query_clock_snapshot(gPmfw.dev, timer_reg, snap);
    s.check(rc == kIOReturnSuccess && snap.umcChannels == 8u &&
            snap.dispclk.count == 5u && snap.dppclk.count == 5u &&
            snap.dispclk.kHz[4] == 1900000u && snap.dppclk.kHz[4] == 1800000u,
            "smu_dal_query_clock_snapshot succeeds on default boot with garnet-dmcub-fw=0");

    // 4. Non-fatal fallback on DALSMC rejection: returns error without latching mailbox.
    gPmfw.reject_hardmin = true;
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 1600000u, 1600000u);
    s.check(rc != kIOReturnSuccess, "DALSMC SetHardMinByFreq rejection returns non-fatal error");
    gPmfw.reject_hardmin = false;
    afterSet = Decoded{};
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 1600000u, 1600000u, 0u, 0u, &afterSet);
    s.check(rc == kIOReturnSuccess && afterSet.ok &&
            afterSet.dispKhz >= 1600000u && afterSet.dppKhz >= 1600000u,
            "subsequent DALSMC raise succeeds cleanly after prior non-fatal rejection");

    // 5. garnet-dalsmc=0 kill-switch disables writes, accepts satisfied live clocks, refuses raises.
    gPmfw.boot_present = true;
    gPmfw.boot_level = 0u;
    s.check(amdgpu::dal_gated_level() == 0u && !amdgpu::smu_dal_clocks_enabled(),
            "garnet-dalsmc=0 opts out cleanly");
    gPmfw.hardmin_clk_order.clear();
    afterSet = Decoded{};
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 1200000u, 1200000u, 0u, 0u, &afterSet);
    s.check(rc == kIOReturnSuccess && gPmfw.hardmin_clk_order.empty(),
            "garnet-dalsmc=0 passes read-only when live clocks already satisfy target");
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 1750000u, 1700000u);
    s.check(rc == kIOReturnNotPermitted && gPmfw.hardmin_clk_order.empty(),
            "garnet-dalsmc=0 refuses clock raise above live DFS clocks with zero mailbox writes");

    // 6. dal_hold_raise works on default boot without requiring explicit E1b first.
    gPmfw.boot_present = false;
    gPmfw.boot_level = 0u;
    gPmfw.disp_did = gPmfw.mhz_to_did(273u);
    gPmfw.dpp_did = gPmfw.mhz_to_did(273u);
    gPmfw.hardmin_disp = 273u;
    gPmfw.hardmin_dpp = 273u;
    gPmfw.sync_clock_regs();
    gPmfw.s1b.gate = rdna4native::kGateOn;
    gPmfw.s1b.positivePass = true;
    HoldRep rep{};
    Decoded after{};
    s.check(amdgpu::dal_hold_pre() == kHpOk, "dal_hold_pre succeeds on default boot");
    s.check(amdgpu::dal_hold_raise(gPmfw.dev, 500000u, 500000u, &rep, &after) == kHrOk &&
            after.ok && after.dispKhz >= 500000u && after.dppKhz >= 500000u,
            "dal_hold_raise succeeds on default boot");
    HoldRep relRep{};
    s.check(amdgpu::dal_hold_release(gPmfw.dev, false, &relRep) == kRlOk,
            "dal_hold_release returns cleanly after default-boot hold");

    // Restore baseline 600 MHz DPM fixture for subsequent legacy step tests.
    const uint32_t baseDpm[5] = { 273u, 300u, 400u, 540u, 600u };
    std::memcpy(gPmfw.dpm_disp, baseDpm, sizeof(baseDpm));
    std::memcpy(gPmfw.dpm_dpp, baseDpm, sizeof(baseDpm));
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
    amdgpu::gfxoff_sync_dev_state_locked(gPmfw.dev, smu);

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
    amdgpu::gfxoff_sync_dev_state_locked(gPmfw.dev, smu2);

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
    amdgpu::gfxoff_sync_dev_state_locked(gPmfw.dev, smu2);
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

    // 6. Boot-arg disabledReason distinction in production gfx_off_boot_init:
    //    absent -> armed ("none"), explicit =0 -> "kill-switch", absent/nonzero with allowArm=false -> "blocked".
    {
        amdgpu::SMUContext smuAbsent {};
        bool armOut = false;
        s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuAbsent, false, 0u, &armOut, true) == kIOReturnSuccess &&
                armOut && amdgpu::gfx_off_telemetry_snapshot(smuAbsent, &snap) &&
                std::strcmp(snap.disabledReason, "none") == 0,
                "gfx_off_boot_init with absent boot-arg arms by default and reports none");

        amdgpu::SMUContext smuKill {};
        armOut = true;
        s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuKill, true, 0u, &armOut, true) == kIOReturnSuccess &&
                !armOut && amdgpu::gfx_off_telemetry_snapshot(smuKill, &snap) &&
                std::strcmp(snap.disabledReason, "kill-switch") == 0,
                "gfx_off_boot_init with garnet-gfxoff=0 reports kill-switch");

        amdgpu::SMUContext smuBlocked {};
        armOut = true;
        s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuBlocked, false, 0u, &armOut, /*allowArm=*/false) == kIOReturnSuccess &&
                !armOut && amdgpu::gfx_off_telemetry_snapshot(smuBlocked, &snap) &&
                std::strcmp(snap.disabledReason, "blocked") == 0,
                "gfx_off_boot_init with absent boot-arg and allowArm=false stays disarmed and reports blocked");
    }

    // 7. compute_power_init with Mode::ForceOff (garnet-idle-clamp=1) stays off even on KCQ submit.
    {
        amdgpu::SMUContext smuCpw {};
        amdgpu::compute_power_init(gPmfw.dev, smuCpw, nullptr, nullptr, rdna4cpw::Mode::ForceOff);
        amdgpu::compute_power_note_kcq_submit(true);
        s.check(!amdgpu::compute_power_needs_immediate_tick() && !amdgpu::compute_power_needs_poll(),
                "compute_power_init(ForceOff) ignores KCQ submit wake requests under idle-clamp");
        amdgpu::compute_power_tick(gPmfw.now_ns + 1000000000ull);
        uint32_t applied = 0u;
        s.check(amdgpu::compute_power_set_mode(gPmfw.dev, rdna4cpw::Mode::ForceOff, &applied) == kIOReturnSuccess &&
                applied == rdna4cpw::kWorkloadDefault,
                "compute_power_init(ForceOff) stays on default workload 0x01 without entering COMPUTE");
        amdgpu::compute_power_stop(/*detach=*/true);
    }

    // 8. compute_power_tick(knownComputeBusy=true) preserves single-consumption compute UMQ wptr
    //    progress across the 5 s lease boundary without double-calling gCpwKcqBusyFn.
    {
        struct OneShotComputeUmq {
            bool     pendingProgress = false;
            uint32_t calls           = 0u;
            static bool poll(void *ctx) {
                auto *self = static_cast<OneShotComputeUmq *>(ctx);
                ++self->calls;
                const bool busy = self->pendingProgress;
                self->pendingProgress = false; // simulates anyComputeQueueBusy(true) consuming wptr
                return busy;
            }
        } umq {};

        amdgpu::SMUContext smuCpw {};
        amdgpu::compute_power_init(gPmfw.dev, smuCpw, &OneShotComputeUmq::poll, &umq, rdna4cpw::Mode::Auto);
        amdgpu::compute_power_note_kcq_submit(true);
        const uint64_t tEnter = gPmfw.now_ns + 100000000ull;
        amdgpu::compute_power_tick(tEnter, /*gfxActivityPct=*/0u, /*knownComputeBusy=*/false);
        uint32_t applied = 0u;
        s.check(amdgpu::compute_power_set_mode(gPmfw.dev, rdna4cpw::Mode::Auto, &applied) == kIOReturnSuccess &&
                applied == (rdna4cpw::kWorkloadDefault | rdna4cpw::kWorkloadCompute),
                "direct compute submit enters COMPUTE workload 0x21");

        // Advance past the 5 s lease while a fast compute UMQ dispatch is consumed once by idle_dpm_timer_cb.
        umq.pendingProgress = true;
        const bool timerConsumed = OneShotComputeUmq::poll(&umq);
        const uint32_t callsAfterTimer = umq.calls;
        const uint64_t tAfterLease = tEnter + rdna4cpw::kLeaseNs + 500000000ull;
        amdgpu::compute_power_tick(tAfterLease, /*gfxActivityPct=*/0u, /*knownComputeBusy=*/timerConsumed);
        s.check(timerConsumed && umq.calls == callsAfterTimer,
                "compute_power_tick(knownComputeBusy=true) does not double-poll gCpwKcqBusyFn");
        // Next quiet tick within the renewed 5 s lease must still hold COMPUTE 0x21!
        gPmfw.now_ns = tAfterLease + 1000000000ull;
        amdgpu::compute_power_tick(gPmfw.now_ns, /*gfxActivityPct=*/0u, /*knownComputeBusy=*/false);
        applied = 0u;
        s.check(amdgpu::compute_power_set_mode(gPmfw.dev, rdna4cpw::Mode::Auto, &applied) == kIOReturnSuccess &&
                applied == (rdna4cpw::kWorkloadDefault | rdna4cpw::kWorkloadCompute),
                "compute_power_tick(knownComputeBusy=true) refreshes lease across 5 s boundary");
        amdgpu::compute_power_stop(/*detach=*/true);
    }

    // 9. Live GFXOFF transition callback, nested RAII balance, awake mirror, and non-blocking guard.
    {
        gPmfw.reset(4u, true);
        amdgpu::SMUContext smuLive {};
        bool liveArmed = false;
        s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuLive, true, 1u, &liveArmed, true) == kIOReturnSuccess &&
                liveArmed && gPmfw.dev.gfxoffAwakeForMmio(),
                "live GFXOFF boot init arms while GC remains awake for MMIO");
        smuLive.gfxoff.hysteresis_enabled = false;
        smuLive.gfxoff.pending_allow      = false;
        amdgpu::gfxoff_sync_dev_state_locked(gPmfw.dev, smuLive);

        struct TransLog {
            uint32_t calls = 0u;
            amdgpu::GfxOffTelemetry last {};
        } transLog {};
        amdgpu::gfx_off_set_telemetry_cb(nullptr, nullptr);
        amdgpu::gfx_off_set_transition_cb(
            [](void *ctx, const amdgpu::GfxOffTelemetry &snap) {
                auto *log = static_cast<TransLog *>(ctx);
                ++log->calls;
                log->last = snap;
            },
            &transLog);

        // Nested ScopedGfxOffGuard early-return unwind leaves disallowCount == 0 and enters GFXOFF.
        auto nestedDiag = [&]() -> bool {
            amdgpu::ScopedGfxOffGuard outer(gPmfw.dev);
            if (!outer.ok()) return false;
            amdgpu::ScopedGfxOffGuard inner(gPmfw.dev);
            if (!inner.ok()) return false;
            amdgpu::GfxOffTelemetry mid {};
            s.check(amdgpu::gfx_off_telemetry_snapshot(smuLive, &mid) &&
                    mid.disallowCount == 2u && gPmfw.dev.gfxoffAwakeForMmio(),
                    "nested ScopedGfxOffGuard exposes live refcount=2 and awake MMIO mirror");
            return false; // simulated error path
        };
        s.check(!nestedDiag(), "simulated diag error unwinds nested guards");
        amdgpu::GfxOffTelemetry postAllow {};
        s.check(amdgpu::gfx_off_telemetry_snapshot(smuLive, &postAllow) &&
                postAllow.disallowCount == 0u && postAllow.allowOps == 1u &&
                !postAllow.hwDisallowed && !gPmfw.dev.gfxoffAwakeForMmio() &&
                transLog.calls == 1u && transLog.last.allowOps == 1u,
                "AllowGfxOff updates live counters, clears gfxoffAwakeForMmio, and fires transition cb");

        // Non-blocking guard refuses asleep GC with kIOReturnBusy without SMU RPC or faulting.
        const uint32_t disBefore = gPmfw.ppsmc_disallow_count;
        s.check(amdgpu::gfx_off_try_disallow_nonblocking(gPmfw.dev, smuLive) == kIOReturnBusy &&
                gPmfw.ppsmc_disallow_count == disBefore && !smuLive.gfxoff.faulted &&
                smuLive.gfxoff.disallow_count == 0u,
                "gfx_off_try_disallow_nonblocking returns Busy on asleep GC with zero SMU traffic");

        // Normal ScopedGfxOffGuard wakes GC, updates mirror + transition cb, and allows non-blocking nest.
        {
            amdgpu::ScopedGfxOffGuard wake(gPmfw.dev);
            s.check(wake.ok() && gPmfw.dev.gfxoffAwakeForMmio() &&
                    transLog.calls == 2u && transLog.last.disallowOps == 1u,
                    "ScopedGfxOffGuard wakes GC, restores gfxoffAwakeForMmio, and fires transition cb");
            s.check(amdgpu::gfx_off_try_disallow_nonblocking(gPmfw.dev, smuLive) == kIOReturnSuccess &&
                    smuLive.gfxoff.disallow_count == 2u,
                    "gfx_off_try_disallow_nonblocking succeeds while GC is awake");
            s.check(amdgpu::gfx_off_ctrl(gPmfw.dev, smuLive, true) == kIOReturnSuccess &&
                    smuLive.gfxoff.disallow_count == 1u,
                    "balanced release after non-blocking acquire restores depth 2->1");
        }
        s.check(smuLive.gfxoff.disallow_count == 0u && transLog.calls == 3u &&
                transLog.last.allowOps == 2u && transLog.last.disallowOps == 1u,
                "outer wake release re-allows GFXOFF cleanly with balanced counters");

        // Underflow on extra release increments underflowCount and refuses without wrapping.
        s.check(amdgpu::gfx_off_ctrl(gPmfw.dev, smuLive, true) == kIOReturnBadArgument &&
                amdgpu::gfx_off_telemetry_snapshot(smuLive, &postAllow) &&
                postAllow.underflowCount == 1u && postAllow.disallowCount == 0u,
                "unmatched Allow increments underflowCount without refcount wrap");

        // Non-blocking SMU lock try-enter works cleanly.
        s.check(amdgpu::smu_lock_try_enter(), "smu_lock_try_enter acquires uncontended SMU lock");
        amdgpu::smu_lock_exit();

        amdgpu::gfx_off_set_transition_cb(nullptr, nullptr);
        (void)amdgpu::gfx_off_teardown(gPmfw.dev, smuLive);
        s.check(gPmfw.dev.gfxoffAwakeForMmio() && gPmfw.dev.gfxoffHwAwakeForTeardown(),
                "unquarantined teardown leaves GC awake for both runtime and teardown MMIO");

        // Quarantined S3/S5 teardown: WillSleep sets gfxoffPowerQuarantined and disallows GFXOFF,
        // then gfx_off_teardown() clears gGfxOffSmu. Runtime MMIO stays fenced while teardown
        // helpers (e.g. rlc_set_clock_gating(..., callerOwnsGfxOff=true)) still observe awake GC.
        gPmfw.reset(4u, true);
        amdgpu::SMUContext smuS3 {};
        bool s3Armed = false;
        s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuS3, true, 1u, &s3Armed, true) == kIOReturnSuccess &&
                s3Armed,
                "S3 teardown test arms GFXOFF");
        smuS3.gfxoff.hysteresis_enabled = false;
        smuS3.gfxoff.pending_allow      = false;
        amdgpu::gfxoff_sync_dev_state_locked(gPmfw.dev, smuS3);
        {
            amdgpu::ScopedGfxOffGuard enter(gPmfw.dev);
            s.check(enter.ok(), "S3 teardown test takes guard before entering GFXOFF");
        }
        s.check(!gPmfw.dev.gfxoffAwakeForMmio() && !gPmfw.dev.gfxoffHwAwakeForTeardown(),
                "asleep GC is neither runtime-awake nor teardown-awake");
        s.check(amdgpu::gfx_off_power_event(gPmfw.dev, smuS3, amdgpu::GfxOffPowerEvent::WillSleep) == kIOReturnSuccess &&
                gPmfw.dev.graphicsPowerQuarantined(),
                "WillSleep disallows GFXOFF and quarantines runtime power paths");
        s.check(amdgpu::gfx_off_teardown(gPmfw.dev, smuS3) == kIOReturnSuccess,
                "gfx_off_teardown succeeds after WillSleep");
        {
            amdgpu::ScopedGfxOffGuard normalGuard(gPmfw.dev);
            s.check(!normalGuard.ok() && normalGuard.status() == kIOReturnNotReady,
                    "normal ScopedGfxOffGuard stays fenced during S3/S5 quarantine");
        }
        s.check(!gPmfw.dev.gfxoffAwakeForMmio() && gPmfw.dev.gfxoffHwAwakeForTeardown(),
                "post-WillSleep teardown keeps runtime MMIO fenced while permitting teardown CG disable");

        // Clean S5 Shutdown: Shutdown sends DisallowGfxOff and sets wakeUnverified+shutdownSeen,
        // then gfx_off_teardown() must still succeed and leave gfxoffHwAwakeForTeardown() true.
        gPmfw.reset(4u, true);
        amdgpu::SMUContext smuS5 {};
        bool s5Armed = false;
        s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuS5, true, 1u, &s5Armed, true) == kIOReturnSuccess &&
                s5Armed,
                "S5 teardown test arms GFXOFF");
        smuS5.gfxoff.hysteresis_enabled = false;
        smuS5.gfxoff.pending_allow      = false;
        amdgpu::gfxoff_sync_dev_state_locked(gPmfw.dev, smuS5);
        {
            amdgpu::ScopedGfxOffGuard enter(gPmfw.dev);
            s.check(enter.ok(), "S5 teardown test enters GFXOFF");
        }
        s.check(amdgpu::gfx_off_power_event(gPmfw.dev, smuS5, amdgpu::GfxOffPowerEvent::Shutdown) == kIOReturnSuccess &&
                gPmfw.dev.graphicsPowerQuarantined(),
                "Shutdown disallows GFXOFF and quarantines runtime power paths");
        s.check(amdgpu::gfx_off_teardown(gPmfw.dev, smuS5) == kIOReturnSuccess &&
                !gPmfw.dev.gfxoffAwakeForMmio() && gPmfw.dev.gfxoffHwAwakeForTeardown(),
                "gfx_off_teardown succeeds after clean Shutdown with awake GC for teardown");

        // S5 Shutdown after unverified S3 wake stays fail-closed.
        gPmfw.reset(4u, true);
        amdgpu::SMUContext smuS5Bad {};
        bool s5BadArmed = false;
        (void)amdgpu::gfx_off_boot_init(gPmfw.dev, smuS5Bad, true, 1u, &s5BadArmed, true);
        (void)amdgpu::gfx_off_power_event(gPmfw.dev, smuS5Bad, amdgpu::GfxOffPowerEvent::HasPoweredOn);
        (void)amdgpu::gfx_off_power_event(gPmfw.dev, smuS5Bad, amdgpu::GfxOffPowerEvent::Shutdown);
        s.check(amdgpu::gfx_off_teardown(gPmfw.dev, smuS5Bad) != kIOReturnSuccess &&
                !gPmfw.dev.gfxoffHwAwakeForTeardown(),
                "Shutdown after unverified S3 wake keeps teardown fail-closed");

        // Fail-closed teardown: if SMU is offline while GC is asleep in GFXOFF, gfx_off_teardown
        // fails and gfxoffHwAwakeForTeardown stays false so teardown skips GC MMIO safely.
        gPmfw.reset(4u, true);
        amdgpu::SMUContext smuFailTd {};
        bool failTdArmed = false;
        s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuFailTd, true, 1u, &failTdArmed, true) == kIOReturnSuccess &&
                failTdArmed,
                "fail-closed teardown test arms GFXOFF");
        smuFailTd.gfxoff.hysteresis_enabled = false;
        smuFailTd.gfxoff.pending_allow      = false;
        amdgpu::gfxoff_sync_dev_state_locked(gPmfw.dev, smuFailTd);
        {
            amdgpu::ScopedGfxOffGuard enter(gPmfw.dev);
            s.check(enter.ok(), "fail-closed teardown test enters GFXOFF");
        }
        gPmfw.dev.smuOnline = false;
        gPmfw.dev.gfxoffPowerQuarantined = true;
        s.check(amdgpu::gfx_off_teardown(gPmfw.dev, smuFailTd) != kIOReturnSuccess &&
                !gPmfw.dev.gfxoffAwakeForMmio() && !gPmfw.dev.gfxoffHwAwakeForTeardown(),
                "failed gfx_off_teardown on offline SMU keeps teardown MMIO fail-closed");
        gPmfw.dev.smuOnline = true;
        gPmfw.dev.gfxoffPowerQuarantined = false;
        smuFailTd.shutdownSeen = true;
        (void)amdgpu::gfx_off_teardown(gPmfw.dev, smuFailTd);
    }

    amdgpu::gfx_off_set_telemetry_cb(nullptr, nullptr);
    amdgpu::gfx_off_set_transition_cb(nullptr, nullptr);
    (void)amdgpu::gfx_off_teardown(gPmfw.dev, smu2);
}

void test_smu_spin_poll_metrics_cache_and_gfxoff_bypass(Suite &s) {
    // 1. Sub-millisecond PPSMC reply completes inside the IODelay(10) spin window
    //    with zero IOSleep(1) calls; >1 ms slow reply falls back to IOSleep(1).
    gPmfw.reset(4u, true);
    gPmfw.dev.ip.setVersion(amdgpu::IPBlock::MP1, amdgpu::IPVersion{14, 0, 2});
    gPmfw.ppsmc_delay_us = 150u;
    gPmfw.ppsmc_delay_calls = 0u;
    gPmfw.ppsmc_sleep_calls = 0u;
    uint32_t echo = 0u;
    s.check(amdgpu::smu_test_message(gPmfw.dev, &echo) == kIOReturnSuccess &&
            gPmfw.ppsmc_delay_calls > 0u && gPmfw.ppsmc_delay_calls <= 100u &&
            gPmfw.ppsmc_sleep_calls == 0u,
            "150 us PPSMC reply resolves via IODelay(10) spin-poll with zero IOSleep(1) calls");

    gPmfw.ppsmc_delay_us = 5000u; // 5 ms > 1 ms spin cap
    gPmfw.ppsmc_delay_calls = 0u;
    gPmfw.ppsmc_sleep_calls = 0u;
    s.check(amdgpu::smu_test_message(gPmfw.dev, &echo) == kIOReturnSuccess &&
            gPmfw.ppsmc_delay_calls > 0u && gPmfw.ppsmc_delay_calls <= 100u &&
            gPmfw.ppsmc_sleep_calls > 0u,
            "5 ms slow PPSMC reply caps IODelay spin at <= 100 iters and falls back to IOSleep(1)");
    gPmfw.ppsmc_delay_us = 0u;

    // 2. smu_read_metrics caches driver_if_version and DriverDramAddr across steady-state
    //    reads (4 RPCs -> 1 RPC), invalidates cleanly on driver-table/S3/BACO transitions,
    //    and self-heals if TransferTableSmu2Dram rejects a cached DRAM address.
    amdgpu::SmuMetrics tableBuf {};
    tableBuf.CurrClock[amdgpu::SMUClk::GFXCLK] = 1750u;
    tableBuf.CurrClock[amdgpu::SMUClk::UCLK]   = 1258u;
    tableBuf.AverageGfxclkFrequencyPreDs       = 1750u;
    tableBuf.AverageGfxActivity                = 12u;
    tableBuf.AvgTemperature[amdgpu::SMUTemp::EDGE]    = 42u;
    tableBuf.AvgTemperature[amdgpu::SMUTemp::HOTSPOT] = 46u;
    amdgpu::smu_set_driver_table(gPmfw.dev, 0x8002e00000ull, &tableBuf, sizeof(tableBuf));

    gPmfw.ppsmc_msg_log.clear();
    amdgpu::SmuMetricsResult mres {};
    s.check(amdgpu::smu_read_metrics(gPmfw.dev, &mres) == kIOReturnSuccess &&
            mres.if_version == 0x33u && mres.layout_verified && mres.values_plausible &&
            mres.metrics.AverageGfxActivity == 12u &&
            gPmfw.ppsmc_msg_log.size() == 4u &&
            gPmfw.ppsmc_msg_log[0] == amdgpu::PPSMC::GetDriverIfVersion &&
            gPmfw.ppsmc_msg_log[1] == amdgpu::PPSMC::SetDriverDramAddrHigh &&
            gPmfw.ppsmc_msg_log[2] == amdgpu::PPSMC::SetDriverDramAddrLow &&
            gPmfw.ppsmc_msg_log[3] == amdgpu::PPSMC::TransferTableSmu2Dram,
            "first smu_read_metrics sends 4 preamble+transfer RPCs and populates cache");

    // Steady-state reads send ONLY 1 RPC (TransferTableSmu2Dram).
    tableBuf.AverageGfxActivity = 18u;
    gPmfw.ppsmc_msg_log.clear();
    s.check(amdgpu::smu_read_metrics(gPmfw.dev, &mres) == kIOReturnSuccess &&
            mres.if_version == 0x33u && mres.layout_verified && mres.values_plausible &&
            mres.metrics.AverageGfxActivity == 18u &&
            gPmfw.ppsmc_msg_log.size() == 1u &&
            gPmfw.ppsmc_msg_log[0] == amdgpu::PPSMC::TransferTableSmu2Dram,
            "steady-state smu_read_metrics reuses cached IF version & DRAM addr (1 RPC)");

    // Self-healing retry when cached TransferTableSmu2Dram fails once.
    gPmfw.ppsmc_msg_log.clear();
    gPmfw.ppsmc_fail_next_transfer = true;
    s.check(amdgpu::smu_read_metrics(gPmfw.dev, &mres) == kIOReturnSuccess &&
            gPmfw.ppsmc_msg_log.size() == 4u &&
            gPmfw.ppsmc_msg_log[0] == amdgpu::PPSMC::TransferTableSmu2Dram &&
            gPmfw.ppsmc_msg_log[1] == amdgpu::PPSMC::SetDriverDramAddrHigh &&
            gPmfw.ppsmc_msg_log[2] == amdgpu::PPSMC::SetDriverDramAddrLow &&
            gPmfw.ppsmc_msg_log[3] == amdgpu::PPSMC::TransferTableSmu2Dram,
            "cached TransferTableSmu2Dram rejection self-heals by re-sending SetDriverDramAddr");

    // Re-registering driver table invalidates DRAM address cache while keeping IF version.
    amdgpu::smu_set_driver_table(gPmfw.dev, 0x8002f00000ull, &tableBuf, sizeof(tableBuf));
    gPmfw.ppsmc_msg_log.clear();
    s.check(amdgpu::smu_read_metrics(gPmfw.dev, &mres) == kIOReturnSuccess &&
            gPmfw.ppsmc_msg_log.size() == 3u &&
            gPmfw.ppsmc_msg_log[0] == amdgpu::PPSMC::SetDriverDramAddrHigh &&
            gPmfw.ppsmc_msg_log[1] == amdgpu::PPSMC::SetDriverDramAddrLow &&
            gPmfw.ppsmc_msg_log[2] == amdgpu::PPSMC::TransferTableSmu2Dram,
            "smu_set_driver_table invalidates cached DRAM addr while keeping IF version");

    // S3 / BACO / unload transitions invalidate both IF version and DRAM address caches.
    amdgpu::SMUContext smuCache {};
    bool armed = false;
    (void)amdgpu::gfx_off_boot_init(gPmfw.dev, smuCache, /*present=*/true, 0u, &armed, true);
    (void)amdgpu::gfx_off_power_event(gPmfw.dev, smuCache, amdgpu::GfxOffPowerEvent::WillSleep);
    amdgpu::gfx_off_s3_reset(gPmfw.dev, smuCache);
    gPmfw.ppsmc_msg_log.clear();
    s.check(amdgpu::smu_read_metrics(gPmfw.dev, &mres) == kIOReturnSuccess &&
            gPmfw.ppsmc_msg_log.size() == 4u &&
            gPmfw.ppsmc_msg_log[0] == amdgpu::PPSMC::GetDriverIfVersion,
            "S3 WillSleep + gfx_off_s3_reset invalidates both metrics preamble caches");

    (void)amdgpu::smu_prepare_mp1_for_unload(gPmfw.dev);
    gPmfw.ppsmc_msg_log.clear();
    s.check(amdgpu::smu_read_metrics(gPmfw.dev, &mres) == kIOReturnSuccess &&
            gPmfw.ppsmc_msg_log.size() == 4u &&
            gPmfw.ppsmc_msg_log[0] == amdgpu::PPSMC::GetDriverIfVersion,
            "smu_prepare_mp1_for_unload invalidates both metrics preamble caches");

    // Implausible metrics read invalidates cached DRAM address so next read re-programs it.
    tableBuf.AverageGfxActivity = 200u; // implausible (> 100%)
    gPmfw.ppsmc_msg_log.clear();
    s.check(amdgpu::smu_read_metrics(gPmfw.dev, &mres) == kIOReturnSuccess &&
            !mres.values_plausible && gPmfw.dev.smuDriverDramAddrMc == 0ull,
            "implausible metrics read invalidates cached DRAM address");
    tableBuf.AverageGfxActivity = 12u;

    // 3. ScopedGfxOffGuard lock-free fast bypass when GFXOFF is disabled via garnet-gfxoff=0:
    //    zero SmuSeq lock acquisitions even while another thread holds SmuSeq.
    s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuCache, /*present=*/true, 0u, &armed, true) == kIOReturnSuccess &&
            !armed && !gPmfw.dev.gfxoffGuardNeeded,
            "gfx_off_boot_init with garnet-gfxoff=0 clears gfxoffGuardNeeded for fast bypass");

    const int locksBefore = gDalShimLockCount;
    {
        amdgpu::ScopedGfxOffGuard fastGuard(gPmfw.dev);
        s.check(fastGuard.ok(), "ScopedGfxOffGuard fast bypass succeeds with GFXOFF OFF");
    }
    s.check(gDalShimLockCount == locksBefore && smuCache.gfxoff.disallow_count == 0u,
            "ScopedGfxOffGuard fast bypass takes zero SmuSeq locks");

    // Prove zero contention while a background thread actively holds SmuSeq.
    struct HoldLockCtx {
        std::atomic<bool> acquired { false };
        std::atomic<bool> release  { false };
    } holdCtx {};
    pthread_t holder {};
    const int rcCreate = pthread_create(
        &holder, nullptr,
        [](void *arg) -> void * {
            auto *c = static_cast<HoldLockCtx *>(arg);
            amdgpu::SmuSeq seq;
            c->acquired.store(seq.held, std::memory_order_release);
            while (!c->release.load(std::memory_order_acquire)) {
                sched_yield();
            }
            return nullptr;
        },
        &holdCtx);
    s.check(rcCreate == 0, "spawned SmuSeq holder thread");
    while (!holdCtx.acquired.load(std::memory_order_acquire)) {
        sched_yield();
    }
    const int locksWhileHeld = gDalShimLockCount;
    {
        amdgpu::ScopedGfxOffGuard concurrentGuard(gPmfw.dev);
        s.check(concurrentGuard.ok(),
                "ScopedGfxOffGuard bypasses without stalling while another thread holds SmuSeq");
    }
    s.check(gDalShimLockCount == locksWhileHeld,
            "concurrent ScopedGfxOffGuard fast bypass performs zero lock acquisitions");
    holdCtx.release.store(true, std::memory_order_release);
    pthread_join(holder, nullptr);

    // 3b. Persistent UMQ disallow_count (e.g. MesUmqManager holding 2 queues) with GFXOFF OFF
    //     must STILL keep gfxoffGuardNeeded==false and bypass SmuSeq under contention.
    s.check(amdgpu::gfx_off_ctrl(gPmfw.dev, smuCache, /*allow=*/false) == kIOReturnSuccess &&
            amdgpu::gfx_off_ctrl(gPmfw.dev, smuCache, /*allow=*/false) == kIOReturnSuccess &&
            smuCache.gfxoff.disallow_count == 2u && !gPmfw.dev.gfxoffGuardNeeded,
            "persistent disallow_count=2 with GFXOFF OFF preserves lock-free bypass");
    {
        HoldLockCtx umqHold {};
        pthread_t umqHolder {};
        s.check(pthread_create(
            &umqHolder, nullptr,
            [](void *arg) -> void * {
                auto *c = static_cast<HoldLockCtx *>(arg);
                amdgpu::SmuSeq seq;
                c->acquired.store(seq.held, std::memory_order_release);
                while (!c->release.load(std::memory_order_acquire)) sched_yield();
                return nullptr;
            },
            &umqHold) == 0, "spawned SmuSeq holder for UMQ bypass check");
        while (!umqHold.acquired.load(std::memory_order_acquire)) sched_yield();
        const int locksBeforeUmq = gDalShimLockCount;
        for (int i = 0; i < 1000; ++i) {
            amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
            if (!g.ok()) { s.check(false, "UMQ bypass guard failed"); break; }
        }
        s.check(gDalShimLockCount == locksBeforeUmq,
                "1000 ScopedGfxOffGuard scopes take zero SmuSeq locks with disallow_count=2 and GFXOFF OFF");
        umqHold.release.store(true, std::memory_order_release);
        pthread_join(umqHolder, nullptr);
    }
    (void)amdgpu::gfx_off_ctrl(gPmfw.dev, smuCache, /*allow=*/true);
    (void)amdgpu::gfx_off_ctrl(gPmfw.dev, smuCache, /*allow=*/true);

    // Direct gfxoffPowerQuarantined write still fails closed immediately even if gfxoffGuardNeeded was false.
    __atomic_store_n(&gPmfw.dev.gfxoffPowerQuarantined, true, __ATOMIC_RELEASE);
    {
        amdgpu::ScopedGfxOffGuard quarGuard(gPmfw.dev);
        s.check(!quarGuard.ok() && quarGuard.status() == kIOReturnNotReady,
                "direct gfxoffPowerQuarantined=true immediately fences ScopedGfxOffGuard fail-closed");
    }
    __atomic_store_n(&gPmfw.dev.gfxoffPowerQuarantined, false, __ATOMIC_RELEASE);

    // Non-S3 / S3 wake recovery: HasPoweredOn fences guardNeeded=true and closes FAST_OPEN;
    // clearing quarantine/wake flags under SmuSeq + calling gfxoff_sync_dev_state_locked
    // immediately restores lock-free bypass on the very first ScopedGfxOffGuard after wake.
    s.check(amdgpu::gfx_off_power_event(gPmfw.dev, smuCache, amdgpu::GfxOffPowerEvent::WillSleep) == kIOReturnSuccess &&
            gPmfw.dev.gfxoffGuardNeeded &&
            (gPmfw.dev.gfxoffFastState & rdna4gfxoff::kGfxOffFastOpenBit) == 0ull &&
            amdgpu::gfx_off_power_event(gPmfw.dev, smuCache, amdgpu::GfxOffPowerEvent::WillPowerOn) == kIOReturnSuccess &&
            amdgpu::gfx_off_power_event(gPmfw.dev, smuCache, amdgpu::GfxOffPowerEvent::HasPoweredOn) == kIOReturnSuccess,
            "sleep/wake transitions latch gfxoffGuardNeeded=true and close FAST_OPEN");
    {
        amdgpu::SmuSeq seq;
        __atomic_store_n(&gPmfw.dev.gfxoffPowerQuarantined, false, __ATOMIC_RELEASE);
        smuCache.sleepPending = false;
        smuCache.wakeUnverified = false;
        amdgpu::gfxoff_sync_dev_state_locked(gPmfw.dev, smuCache);
    }
    s.check(!gPmfw.dev.gfxoffGuardNeeded &&
            (gPmfw.dev.gfxoffFastState & rdna4gfxoff::kGfxOffFastOpenBit) != 0ull,
            "gfxoff_sync_dev_state_locked immediately restores bypass & FAST_OPEN on S3 wake");
    const int locksAfterWake = gDalShimLockCount;
    {
        amdgpu::ScopedGfxOffGuard postWake1(gPmfw.dev);
        s.check(postWake1.ok(), "first ScopedGfxOffGuard after wake uses lock-free fast bypass");
    }
    s.check(gDalShimLockCount == locksAfterWake,
            "first ScopedGfxOffGuard after S3 wake acquires zero SmuSeq locks");

    // 4. Armed GFXOFF (garnet-gfxoff=1): lock-free awake fast path + concurrent pthread stress test.
    //    Proves: (a) zero SmuSeq contention when GC is already awake even with hw_enabled=true;
    //            (b) zero AllowGfxOff while any fast-path reader is in its critical section;
    //            (c) zero refcount leak/underflow across timer AllowGfxOff & S3 quarantine races.
    s.check(amdgpu::gfx_off_boot_init(gPmfw.dev, smuCache, /*present=*/true, 1u, &armed, true) == kIOReturnSuccess &&
            armed && gPmfw.dev.gfxoffGuardNeeded &&
            (gPmfw.dev.gfxoffFastState & rdna4gfxoff::kGfxOffFastOpenBit) != 0ull,
            "armed garnet-gfxoff=1 opens lock-free awake fast path while GC is awake");
    {
        HoldLockCtx armedHold {};
        pthread_t armedHolder {};
        s.check(pthread_create(
            &armedHolder, nullptr,
            [](void *arg) -> void * {
                auto *c = static_cast<HoldLockCtx *>(arg);
                amdgpu::SmuSeq seq;
                c->acquired.store(seq.held, std::memory_order_release);
                while (!c->release.load(std::memory_order_acquire)) sched_yield();
                return nullptr;
            },
            &armedHold) == 0, "spawned SmuSeq holder for armed GFXOFF fast-path check");
        while (!armedHold.acquired.load(std::memory_order_acquire)) sched_yield();
        const int locksBeforeArmed = gDalShimLockCount;
        for (int i = 0; i < 2000; ++i) {
            amdgpu::ScopedGfxOffGuard g(gPmfw.dev);
            if (!g.ok() || !gPmfw.dev.gfxoffAwakeForMmio()) {
                s.check(false, "armed GFXOFF fast-path guard failed");
                break;
            }
        }
        s.check(gDalShimLockCount == locksBeforeArmed,
                "2000 armed-GFXOFF ScopedGfxOffGuard scopes take zero SmuSeq locks while awake");
        armedHold.release.store(true, std::memory_order_release);
        pthread_join(armedHolder, nullptr);
    }

    // Concurrent race-freedom stress: 4 reader threads vs timer AllowGfxOff thread.
    struct StressCtx {
        amdgpu::DeviceContext *dev { nullptr };
        amdgpu::SMUContext    *smu { nullptr };
        std::atomic<uint32_t>  inCritical { 0u };
        std::atomic<bool>      hwGfxOffAllowed { false };
        std::atomic<uint32_t>  sleepWhileActiveViolations { 0u };
        std::atomic<uint32_t>  awakeCheckViolations { 0u };
        std::atomic<uint32_t>  completedScopes { 0u };
        std::atomic<uint32_t>  allowAttempts { 0u };
        std::atomic<uint64_t>  maxFakeNow { 5000000000ull };
        std::atomic<bool>      stop { false };
    } stress {};
    stress.dev = &gPmfw.dev;
    stress.smu = &smuCache;

    // Observe AllowGfxOff / DisallowGfxOff synchronously at the simulated PMFW
    // mailbox boundary (under SmuSeq). gfx_off_set_transition_cb runs after
    // SmuSeq release via gfxoff_flush_notify with a staged snapshot, so a worker
    // can legitimately wake GC via DisallowGfxOff and enter inCritical before
    // a stale AllowGfxOff telemetry callback is delivered.
    gPmfw.ppsmc_msg_hook_ctx = &stress;
    gPmfw.ppsmc_msg_hook = [](void *ctx, uint32_t msg) {
        auto *sc = static_cast<StressCtx *>(ctx);
        if (msg == amdgpu::PPSMC::AllowGfxOff) {
            if (sc->inCritical.load(std::memory_order_seq_cst) != 0u ||
                (__atomic_load_n(&sc->dev->gfxoffFastState, __ATOMIC_SEQ_CST) &
                 rdna4gfxoff::kGfxOffFastCountMask) != 0ull) {
                sc->sleepWhileActiveViolations.fetch_add(1u, std::memory_order_relaxed);
            }
            sc->hwGfxOffAllowed.store(true, std::memory_order_seq_cst);
        } else if (msg == amdgpu::PPSMC::DisallowGfxOff) {
            sc->hwGfxOffAllowed.store(false, std::memory_order_seq_cst);
        }
    };

    pthread_t workers[4] {};
    for (int i = 0; i < 4; ++i) {
        s.check(pthread_create(
            &workers[i], nullptr,
            [](void *arg) -> void * {
                auto *sc = static_cast<StressCtx *>(arg);
                for (int it = 0; it < 4000; ++it) {
                    amdgpu::ScopedGfxOffGuard g(*sc->dev);
                    if (g.ok()) {
                        sc->inCritical.fetch_add(1u, std::memory_order_seq_cst);
                        if (!sc->dev->gfxoffAwakeForMmio() ||
                            sc->hwGfxOffAllowed.load(std::memory_order_seq_cst)) {
                            sc->awakeCheckViolations.fetch_add(1u, std::memory_order_relaxed);
                        }
                        if ((it & 63) == 0) sched_yield();
                        sc->inCritical.fetch_sub(1u, std::memory_order_seq_cst);
                        sc->completedScopes.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                return nullptr;
            },
            &stress) == 0, "spawned concurrent ScopedGfxOffGuard worker");
    }

    pthread_t timerThr {};
    s.check(pthread_create(
        &timerThr, nullptr,
        [](void *arg) -> void * {
            auto *sc = static_cast<StressCtx *>(arg);
            uint64_t fakeNow = 5000000000ull;
            while (!sc->stop.load(std::memory_order_acquire)) {
                fakeNow += 2000000000ull;
                sc->maxFakeNow.store(fakeNow, std::memory_order_release);
                uint32_t rearmMs = 0u;
                (void)amdgpu::gfx_off_idle_timer_tick(*sc->dev, *sc->smu, fakeNow, &rearmMs);
                sc->allowAttempts.fetch_add(1u, std::memory_order_relaxed);
                sched_yield();
            }
            return nullptr;
        },
        &stress) == 0, "spawned concurrent AllowGfxOff timer thread");

    for (int i = 0; i < 4; ++i) pthread_join(workers[i], nullptr);
    stress.stop.store(true, std::memory_order_release);
    pthread_join(timerThr, nullptr);
    gPmfw.ppsmc_msg_hook = nullptr;
    gPmfw.ppsmc_msg_hook_ctx = nullptr;

    s.check(stress.completedScopes.load() == 16000u &&
            stress.sleepWhileActiveViolations.load() == 0u &&
            stress.awakeCheckViolations.load() == 0u &&
            (gPmfw.dev.gfxoffFastState & rdna4gfxoff::kGfxOffFastCountMask) == 0ull &&
            smuCache.gfxoff.disallow_count == 0u &&
            smuCache.gfxoff.underflow_count == 0u,
            "concurrent pthread stress: 16000 scopes, zero AllowGfxOff-while-active, zero leaks/underflows");

    // Once quiet, two timer ticks (1st consumes ACTIVITY, 2nd closes FAST_OPEN) enter GFXOFF cleanly.
    uint32_t rearmMs = 0u;
    const uint64_t quietNow = stress.maxFakeNow.load(std::memory_order_acquire) + 10000000000ull;
    (void)amdgpu::gfx_off_idle_timer_tick(gPmfw.dev, smuCache, quietNow, &rearmMs);
    (void)amdgpu::gfx_off_idle_timer_tick(gPmfw.dev, smuCache, quietNow + 2000000000ull, &rearmMs);
    s.check(!smuCache.gfxoff.hw_disallowed &&
            (gPmfw.dev.gfxoffFastState & rdna4gfxoff::kGfxOffFastOpenBit) == 0ull,
            "quiet idle timer enters GFXOFF and closes FAST_OPEN cleanly");
    {
        // Next ScopedGfxOffGuard wakes from GFXOFF via slow path and re-opens FAST_OPEN.
        amdgpu::ScopedGfxOffGuard wakeGuard(gPmfw.dev);
        s.check(wakeGuard.ok() && smuCache.gfxoff.hw_disallowed &&
                (gPmfw.dev.gfxoffFastState & rdna4gfxoff::kGfxOffFastOpenBit) != 0ull,
                "0 -> 1 wake from GFXOFF takes slow path and re-opens FAST_OPEN");
    }

    // 5. End-to-end armed GFXOFF + mapped idle MES UMQ lifecycle:
    //    - Control-plane ScopedGfxOffGuard (createQueue) releases refcount to 0 while UMQ stays mapped.
    //    - Active UMQ ring (garnet_umq_ring_busy) defers AllowGfxOff and rearms hysteresis window.
    //    - Idle mapped UMQ lets AllowGfxOff fire cleanly (!hw_disallowed, allow_ops incremented, 0 underflows).
    //    - Subsequent control-plane ScopedGfxOffGuard (destroyQueue) wakes GC cleanly via DisallowGfxOff.
    {
        struct UmqRingProbe {
            uint32_t rptr { 0u };
            uint64_t wptr { 0ull };
            uint64_t lastGfxOffWptr { 0ull };
            uint32_t ringBytes { 65536u };
            uint32_t calls { 0u };
        } umqProbe {};

        amdgpu::gfx_off_set_activity_hooks(
            [](void *ctx) -> bool {
                auto *p = static_cast<UmqRingProbe *>(ctx);
                p->calls++;
                bool moved = false;
                const bool busy = garnet_umq_ring_busy(p->rptr, p->wptr, p->ringBytes,
                                                       p->lastGfxOffWptr, &moved);
                if (moved) p->lastGfxOffWptr = p->wptr;
                return busy;
            },
            &umqProbe, nullptr, nullptr);

        // Simulate createQueue MES_ADD_QUEUE control-plane guard, leaving UMQ mapped & active.
        const uint32_t allowsBefore = gPmfw.ppsmc_allow_count;
        {
            amdgpu::ScopedGfxOffGuard createRpcGuard(gPmfw.dev);
            s.check(createRpcGuard.ok() && smuCache.gfxoff.hw_disallowed,
                    "UMQ createQueue ScopedGfxOffGuard wakes GC cleanly");
        }
        s.check(smuCache.gfxoff.disallow_count == 0u && smuCache.gfxoff.pending_allow,
                "UMQ createQueue release drops disallow_count to 0 and arms idle AllowGfxOff while UMQ stays mapped");

        // UMQ submits work via BAR2 doorbell (wptr=64, rptr=0): idle timer MUST defer AllowGfxOff.
        umqProbe.wptr = 64ull;
        umqProbe.rptr = 0u;
        uint64_t tUmq = quietNow + 10000000000ull;
        uint32_t umqRearm = 0u;
        s.check(amdgpu::gfx_off_idle_timer_tick(gPmfw.dev, smuCache, tUmq, &umqRearm) == kIOReturnSuccess &&
                umqRearm == rdna4gfxoff::kGfxOffIdleDelayMs &&
                smuCache.gfxoff.hw_disallowed &&
                gPmfw.ppsmc_allow_count == allowsBefore &&
                umqProbe.calls == 1u,
                "active UMQ (rptr=0, wptr=64) defers AllowGfxOff and rearms 1000 ms hysteresis");

        // GPU finishes UMQ work (rptr catches up to 64) and goes quiet:
        // 1st quiet tick consumes createRpcGuard's fast-path ACTIVITY bit; 2nd enters GFXOFF!
        umqProbe.rptr = 64u;
        tUmq += 2000000000ull;
        umqRearm = 0u;
        s.check(amdgpu::gfx_off_idle_timer_tick(gPmfw.dev, smuCache, tUmq, &umqRearm) == kIOReturnSuccess &&
                umqRearm == rdna4gfxoff::kGfxOffIdleDelayMs &&
                smuCache.gfxoff.hw_disallowed &&
                gPmfw.ppsmc_allow_count == allowsBefore,
                "first quiet tick after fast-path UMQ create consumes ACTIVITY and defers one hysteresis window");

        tUmq += 2000000000ull;
        umqRearm = 0u;
        s.check(amdgpu::gfx_off_idle_timer_tick(gPmfw.dev, smuCache, tUmq, &umqRearm) == kIOReturnSuccess &&
                umqRearm == 0u &&
                !smuCache.gfxoff.hw_disallowed &&
                (gPmfw.dev.gfxoffFastState & rdna4gfxoff::kGfxOffFastOpenBit) == 0ull &&
                gPmfw.ppsmc_allow_count == allowsBefore + 1u &&
                smuCache.gfxoff.disallow_count == 0u &&
                smuCache.gfxoff.underflow_count == 0u,
                "idle mapped UMQ allows PPSMC::AllowGfxOff cleanly with zero refcount leaks or underflows");

        // Subsequent destroyQueue control-plane ScopedGfxOffGuard wakes GC cleanly from GFXOFF.
        {
            amdgpu::ScopedGfxOffGuard destroyRpcGuard(gPmfw.dev);
            s.check(destroyRpcGuard.ok() && smuCache.gfxoff.hw_disallowed &&
                    (gPmfw.dev.gfxoffFastState & rdna4gfxoff::kGfxOffFastOpenBit) != 0ull,
                    "UMQ destroyQueue ScopedGfxOffGuard wakes GC from GFXOFF via DisallowGfxOff");
        }
        s.check(smuCache.gfxoff.disallow_count == 0u && smuCache.gfxoff.underflow_count == 0u,
                "UMQ destroyQueue guard unwinds cleanly back to disallow_count=0");

        amdgpu::gfx_off_set_activity_hooks(nullptr, nullptr, nullptr, nullptr);
    }

    (void)amdgpu::gfx_off_teardown(gPmfw.dev, smuCache);
}

void test_runtime_dalsmc_non_latching_and_resilience(Suite &s) {
    gPmfw.reset(0u, false);
    const uint32_t hiDisp[5] = { 273u, 600u, 1000u, 1200u, 1600u };
    const uint32_t hiDpp[5]  = { 273u, 600u, 1000u, 1200u, 1600u };
    std::memcpy(gPmfw.dpm_disp, hiDisp, sizeof(hiDisp));
    std::memcpy(gPmfw.dpm_dpp, hiDpp, sizeof(hiDpp));
    amdgpu::smu_dal_reset_pipe_display_clocks();

    // 1. Transient mailbox timeout in smu_dal_set_display_clocks MUST NOT latch gLatched;
    //    subsequent DP/HDMI modeset clock raises must recover cleanly without reboot.
    gPmfw.hang_mailbox = true;
    Decoded after {};
    IOReturn rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 780000u, 750000u, 1200000u, 1200000u, &after);
    s.check(rc == kIOReturnTimeout, "transient DALSMC hang returns kIOReturnTimeout");

    gPmfw.hang_mailbox = false;
    gPmfw.regs[kRegMsg] = 0u;
    gPmfw.regs[kRegResp] = kRespOk;
    after = Decoded {};
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 780000u, 750000u, 1200000u, 1200000u, &after);
    s.check(rc == kIOReturnSuccess && after.ok && after.dispKhz >= 780000u && after.dppKhz >= 750000u,
            "runtime smu_dal_set_display_clocks recovers cleanly after prior timeout (non-latching)");

    // 2. Fast DALSMC replies complete via IODelay spin-poll with ZERO IOSleep calls.
    gPmfw.ppsmc_sleep_calls = 0u;
    gPmfw.ppsmc_delay_calls = 0u;
    after = Decoded {};
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 815000u, 815000u, 1200000u, 1200000u, &after);
    s.check(rc == kIOReturnSuccess && gPmfw.ppsmc_sleep_calls == 0u && after.dispKhz >= 815000u,
            "fast DALSMC raise completes via spin-poll with zero IOSleep stalls");

    // 3. In-flight preResp == 0 drains boundedly via IODelay spin-poll instead of failing immediately.
    gPmfw.ppsmc_sleep_calls = 0u;
    gPmfw.regs[kRegResp] = 0u;
    gPmfw.regs[kRegMsg]  = 0u;
    gPmfw.dal_pre_drain_polls_left = 3u;
    after = Decoded {};
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 855000u, 855000u, 1200000u, 1200000u, &after);
    s.check(rc == kIOReturnSuccess && gPmfw.dal_pre_drain_polls_left == 0u &&
            gPmfw.ppsmc_sleep_calls == 0u && after.dispKhz >= 855000u,
            "in-flight preResp == 0 drains boundedly and succeeds without sleeping");

    // 4. Transient kRespRejectedBusy (0xFC) retries and succeeds cleanly.
    gPmfw.dal_busy_rejects_left = 2u;
    after = Decoded {};
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 900000u, 880000u, 1200000u, 1200000u, &after);
    s.check(rc == kIOReturnSuccess && gPmfw.dal_busy_rejects_left == 0u && after.dispKhz >= 900000u,
            "transient kRespRejectedBusy (0xFC) retries and succeeds");

    // 5. ReturnHardMinStatus timeout after SetHardMinByFreq already raised live DFS clocks succeeds.
    gPmfw.hang_hm_status = true;
    after = Decoded {};
    rc = amdgpu::smu_dal_set_display_clocks(gPmfw.dev, 1000000u, 945000u, 1200000u, 1200000u, &after);
    s.check(rc == kIOReturnSuccess && after.ok && after.dispKhz >= 1000000u && after.dppKhz >= 945000u,
            "ReturnHardMinStatus timeout accepts already-satisfied live DFS clocks");
    gPmfw.hang_hm_status = false;
    gPmfw.regs[kRegMsg] = 0u;
    gPmfw.regs[kRegResp] = kRespOk;
    amdgpu::smu_dal_reset_pipe_display_clocks();
}

void test_display_clock_lowering_and_requested_hardmin(Suite &s) {
    // 1. Pure helpers: kill-switch parsing, raise-skip vs requested hard-min, and LowerPlan.
    s.check(dispclk_lower_boot_enabled(false, 0u) &&
            dispclk_lower_boot_enabled(true, 1u) &&
            !dispclk_lower_boot_enabled(true, 0u),
            "garnet-dispclk-lower defaults ON and disables strictly on =0");
    s.check(!raise_skip_allowed(0u, 0u, 300000u, 300000u) &&
            !raise_skip_allowed(624000u, 612000u, 900000u, 880000u) &&
            raise_skip_allowed(900000u, 880000u, 624000u, 612000u),
            "raise_skip_allowed requires tracked SMU hard-min >= need");
    {
        const uint32_t pipesDisp[4] = { 624000u, 0u, 780000u, 0u };
        const uint32_t pipesDpp[4]  = { 612000u, 0u, 765000u, 0u };
        const LowerPlan lp = plan_display_clock_lower(
            1480000u, 1450000u, pipesDisp, pipesDpp, 273000u, 273000u, 273u, 273u);
        s.check(lp.lowerDisp && lp.lowerDpp &&
                lp.targetDispMhz == 780u && lp.targetDppMhz == 765u,
                "plan_display_clock_lower clamps to max active pipe floor across heads");
    }

    // 2. Runtime raise -> lower (DPPCLK first, then DISPCLK) -> re-raise while live DFS stays high.
    gPmfw.reset(0u, false);
    const uint32_t hiDisp[5] = { 273u, 600u, 1000u, 1200u, 1600u };
    const uint32_t hiDpp[5]  = { 273u, 600u, 1000u, 1200u, 1600u };
    std::memcpy(gPmfw.dpm_disp, hiDisp, sizeof(hiDisp));
    std::memcpy(gPmfw.dpm_dpp, hiDpp, sizeof(hiDpp));
    amdgpu::smu_dal_reset_pipe_display_clocks();

    uint32_t reqDisp = 0u, reqDpp = 0u;
    s.check(!amdgpu::smu_dal_requested_display_clocks(&reqDisp, &reqDpp) &&
            !amdgpu::smu_dal_requested_clocks_satisfy(300000u, 300000u),
            "fresh/reset state has no requested hard-min and never skips initial raise");

    // Raise pipe 0 to 1480/1450 MHz (captures 273 MHz boot floor first).
    gPmfw.hardmin_clk_order.clear();
    Decoded after {};
    IOReturn rc = amdgpu::smu_dal_set_pipe_display_clocks(
        gPmfw.dev, 0u, 1480000u, 1450000u, 1600000u, 1600000u, &after);
    s.check(rc == kIOReturnSuccess &&
            amdgpu::smu_dal_requested_display_clocks(&reqDisp, &reqDpp) &&
            reqDisp == 1480000u && reqDpp == 1450000u &&
            gPmfw.hardmin_clk_order.size() == 2u &&
            gPmfw.hardmin_clk_order[0] == kClkDispclk &&
            gPmfw.hardmin_clk_order[1] == kClkDppclk,
            "raise sends DISPCLK before DPPCLK and tracks requested hard-min");

    // Record slower mode on pipe 0 (624/612 MHz) and active ODM partner on pipe 1 (780/765 MHz):
    // lowering must clamp to pipe 1 (780/765 MHz) and send DPPCLK (7) BEFORE DISPCLK (6).
    amdgpu::smu_dal_record_pipe_display_clocks(0u, 624000u, 612000u);
    amdgpu::smu_dal_record_pipe_display_clocks(1u, 780000u, 765000u);
    gPmfw.hardmin_clk_order.clear();
    rc = amdgpu::smu_dal_lower_display_clocks_to_floors(gPmfw.dev, 1600000u, 1600000u, &after);
    s.check(rc == kIOReturnSuccess &&
            gPmfw.hardmin_disp == 780u && gPmfw.hardmin_dpp == 765u &&
            gPmfw.hardmin_clk_order.size() == 2u &&
            gPmfw.hardmin_clk_order[0] == kClkDppclk &&
            gPmfw.hardmin_clk_order[1] == kClkDispclk &&
            amdgpu::smu_dal_requested_display_clocks(&reqDisp, &reqDpp) &&
            reqDisp == 780000u && reqDpp == 765000u,
            "lower clamps to active sibling/ODM/phantom pipe floor and sends DPPCLK before DISPCLK");

    // Clear pipe 1 (partner/secondary/phantom) -> lowers further to pipe 0 (624/612 MHz).
    amdgpu::smu_dal_clear_pipe_display_clocks(1u);
    gPmfw.hardmin_clk_order.clear();
    rc = amdgpu::smu_dal_lower_display_clocks_to_floors(gPmfw.dev, 1600000u, 1600000u, &after);
    s.check(rc == kIOReturnSuccess &&
            gPmfw.hardmin_disp == 624u && gPmfw.hardmin_dpp == 612u &&
            gPmfw.hardmin_clk_order.size() == 2u &&
            gPmfw.hardmin_clk_order[0] == kClkDppclk &&
            gPmfw.hardmin_clk_order[1] == kClkDispclk,
            "clearing higher pipe floor allows lowering to remaining active pipe floor");

    // Simulate PMFW holding live DFS high (1500 MHz) despite lowered 624/612 MHz hard-min:
    // (a) repeated lower MUST be a zero-RPC no-op (never loops on live DFS);
    // (b) re-raise to 900/880 MHz MUST NOT skip on high live DFS and sends DISPCLK then DPPCLK.
    gPmfw.disp_did = gPmfw.mhz_to_did(1500u);
    gPmfw.dpp_did  = gPmfw.mhz_to_did(1500u);
    gPmfw.sync_clock_regs();
    gPmfw.hardmin_clk_order.clear();
    rc = amdgpu::smu_dal_lower_display_clocks_to_floors(gPmfw.dev, 1600000u, 1600000u, &after);
    s.check(rc == kIOReturnSuccess && gPmfw.hardmin_clk_order.empty(),
            "repeated lower with high live DFS is a zero-RPC no-op");
    s.check(!amdgpu::smu_dal_requested_clocks_satisfy(900000u, 880000u),
            "re-raise never skips when requested hard-min (624/612) < need (900/880) despite 1500 MHz live DFS");
    rc = amdgpu::smu_dal_set_pipe_display_clocks(
        gPmfw.dev, 0u, 900000u, 880000u, 1600000u, 1600000u, &after);
    s.check(rc == kIOReturnSuccess &&
            gPmfw.hardmin_disp == 900u && gPmfw.hardmin_dpp == 880u &&
            gPmfw.hardmin_clk_order.size() == 2u &&
            gPmfw.hardmin_clk_order[0] == kClkDispclk &&
            gPmfw.hardmin_clk_order[1] == kClkDppclk,
            "re-raise issues DISPCLK before DPPCLK and restores hard-min to 900/880 MHz");

    // 3. Kill-switches & transition guard: garnet-dispclk-lower=0, garnet-dalsmc=0, displayTransitionBusy().
    amdgpu::smu_dal_clear_pipe_display_clocks(0u);
    gPmfw.lower_boot_present = true;
    gPmfw.lower_boot_val = 0u;
    gPmfw.hardmin_clk_order.clear();
    s.check(!amdgpu::smu_dal_dispclk_lower_enabled() &&
            amdgpu::smu_dal_lower_display_clocks_to_floors(gPmfw.dev) == kIOReturnNotPermitted &&
            gPmfw.hardmin_clk_order.empty(),
            "garnet-dispclk-lower=0 refuses lowering with zero mailbox writes");
    gPmfw.lower_boot_present = false;

    gPmfw.boot_present = true;
    gPmfw.boot_level = 0u;
    gPmfw.hardmin_clk_order.clear();
    s.check(amdgpu::smu_dal_lower_display_clocks_to_floors(gPmfw.dev) == kIOReturnNotPermitted &&
            gPmfw.hardmin_clk_order.empty(),
            "garnet-dalsmc=0 refuses lowering with zero mailbox writes");
    gPmfw.boot_present = false;

    gTrialBusy = true;
    gPmfw.hardmin_clk_order.clear();
    s.check(amdgpu::smu_dal_lower_display_clocks_to_floors(gPmfw.dev) == kIOReturnBusy &&
            gPmfw.hardmin_clk_order.empty(),
            "displayTransitionBusy() blocks lowering with zero mailbox writes");
    gTrialBusy = false;

    // 4. Clearing all pipes lowers to boot/VBIOS floor (273 MHz), never below it.
    gPmfw.hardmin_clk_order.clear();
    rc = amdgpu::smu_dal_lower_display_clocks_to_floors(gPmfw.dev, 1600000u, 1600000u, &after);
    s.check(rc == kIOReturnSuccess &&
            gPmfw.hardmin_disp == 273u && gPmfw.hardmin_dpp == 273u &&
            gPmfw.hardmin_clk_order.size() == 2u &&
            gPmfw.hardmin_clk_order[0] == kClkDppclk &&
            gPmfw.hardmin_clk_order[1] == kClkDispclk,
            "clearing all pipe floors lowers cleanly down to boot/VBIOS floor (273 MHz)");

    // 5. S3 resume reset clears requested hard-min cleanly.
    amdgpu::smu_dal_reset_pipe_display_clocks();
    s.check(!amdgpu::smu_dal_requested_display_clocks(&reqDisp, &reqDpp) &&
            reqDisp == 0u && reqDpp == 0u,
            "smu_dal_reset_pipe_display_clocks resets requested hard-min on init/S3 resume");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    dalshim_delay_hook() = &dalshim_delay_impl;
    Suite s;
    test_pure_decoders_and_allowlist(s);
    test_default_boot_clocks_and_snapshot(s);
    test_runtime_dalsmc_non_latching_and_resilience(s);
    test_display_clock_lowering_and_requested_hardmin(s);
    test_dal_steps_hold_and_fams2(s);
    test_gfxoff_breaker_and_scoped_guard(s);
    test_smu_spin_poll_metrics_cache_and_gfxoff_bypass(s);
    std::printf("native_s2_dal_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
