// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMU DALSMC mailbox sender, guarded DISPCLK/DPPCLK experiment runner,
// clock-hold driver, read-only clock snapshot, and FAMS2/SubVP CAB control.

#include "smu_dal.h"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOReturn.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "GarnetNativeABI.h"
#include "amdgpu_log.h"
#include "amdgpu_smu.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn_display_pipe.h"
#include "native_s1b.h"

#define DAL_LOG(fmt, ...) ::amdgpu::rdna4_logf("DALSMC: " fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

using namespace rdna4dal;

volatile uint32_t gOwner    = kOwnerIdle;
volatile uint32_t gLatched  = 0u;
bool              gE1bDone  = false;
uint32_t          gMaxDisp  = 0u;
uint32_t          gMaxDpp   = 0u;
uint32_t          gMinDisp  = 0u;
uint32_t          gMinDpp   = 0u;
uint32_t          gReqDispKhz       = 0u;
uint32_t          gReqDppKhz        = 0u;
uint32_t          gBootDispFloorKhz = 0u;
uint32_t          gBootDppFloorKhz  = 0u;
HoldCtl           gHold     = { kHsIdle, &gOwner, {}, 0u, 0u };
constexpr uint32_t kMaxClockPipes = 4u;
uint32_t          gPipeDispFloorKhz[kMaxClockPipes] = {};
uint32_t          gPipeDppFloorKhz[kMaxClockPipes]  = {};

void clamp_to_active_pipe_floors(uint32_t &dispClkKhz, uint32_t &dppClkKhz) {
    for (uint32_t i = 0u; i < kMaxClockPipes; ++i) {
        const uint32_t fDisp = __atomic_load_n(&gPipeDispFloorKhz[i], __ATOMIC_ACQUIRE);
        const uint32_t fDpp  = __atomic_load_n(&gPipeDppFloorKhz[i], __ATOMIC_ACQUIRE);
        if (fDisp > dispClkKhz) dispClkKhz = fDisp;
        if (fDpp > dppClkKhz) dppClkKhz = fDpp;
    }
}

void snapshot_active_pipe_floors(uint32_t dispOut[kMaxClockPipes], uint32_t dppOut[kMaxClockPipes]) {
    for (uint32_t i = 0u; i < kMaxClockPipes; ++i) {
        dispOut[i] = __atomic_load_n(&gPipeDispFloorKhz[i], __ATOMIC_ACQUIRE);
        dppOut[i]  = __atomic_load_n(&gPipeDppFloorKhz[i], __ATOMIC_ACQUIRE);
    }
}

uint64_t now_us() {
    uint64_t absTime = 0;
    uint64_t ns = 0;
    clock_get_uptime(&absTime);
    absolutetime_to_nanoseconds(absTime, &ns);
    return ns / 1000ull;
}

bool reg_mapped(const DeviceContext &dev, uint32_t regDword) {
    if (!dev.rmmio) return false;
    const uint64_t endByte = static_cast<uint64_t>(regDword) * 4ull + 4ull;
    return endByte <= dev.rmmioSize;
}

void resolve_mailbox_regs(const DeviceContext &dev, uint32_t &argReg,
                          uint32_t &respReg, uint32_t &msgReg) {
    const uint32_t mp1Seg1 = dev.ip.getBase(IPBlock::MP1, 1);
    argReg  = resolve_reg(mp1Seg1, kMp1DalArgOff,  kRegArg);
    respReg = resolve_reg(mp1Seg1, kMp1DalRespOff, kRegResp);
    msgReg  = resolve_reg(mp1Seg1, kMp1DalMsgOff,  kRegMsg);
}

uint32_t resolve_dentist_reg(const DeviceContext &dev) {
    return resolve_reg(dev.ip.getBase(IPBlock::DMU, 1), kDmuDentistOff, kRegDentist);
}

bool read_display_clocks(const DeviceContext &dev, Decoded *out) {
    if (!out) return false;
    const uint32_t dentistReg = resolve_dentist_reg(dev);
    if (!reg_mapped(dev, kRegPllReq) || !reg_mapped(dev, kRegDfs0) ||
        !reg_mapped(dev, kRegDfs1) || !reg_mapped(dev, dentistReg)) {
        *out = Decoded {};
        return false;
    }
    const uint32_t pll     = RREG32(dev, kRegPllReq);
    const uint32_t dfs0    = RREG32(dev, kRegDfs0);
    const uint32_t dfs1    = RREG32(dev, kRegDfs1);
    const uint32_t dentist = RREG32(dev, dentistReg);
    *out = decode_clocks(pll, dfs0, dfs1, dentist);
    return out->ok;
}

uint32_t read_boot_level_arg() {
    uint32_t val = 0u;
    if (!PE_parse_boot_argn("garnet-dalsmc", &val, sizeof(val))) return 4u;
    return (val >= 1u && val <= 4u) ? val : 0u;
}

bool read_dispclk_lower_enabled() {
    uint32_t val = 1u;
    const bool present = PE_parse_boot_argn("garnet-dispclk-lower", &val, sizeof(val));
    return dispclk_lower_boot_enabled(present, val);
}

// Capture boot/VBIOS live DFS clocks once under SmuSeq before our first hard-min raise
// so lowering never drops below an unrecorded UEFI GOP primary pipe's floor.
void capture_boot_floor_locked(const DeviceContext &dev, uint32_t capDispMhz, uint32_t capDppMhz) {
    if (gBootDispFloorKhz != 0u && gBootDppFloorKhz != 0u) return;
    Decoded boot {};
    if (!read_display_clocks(dev, &boot) || !boot.ok) return;
    uint32_t bd = boot.dispKhz;
    uint32_t bp = boot.dppKhz;
    if (capDispMhz > 0u && bd > capDispMhz * 1000u) bd = capDispMhz * 1000u;
    if (capDppMhz > 0u && bp > capDppMhz * 1000u)   bp = capDppMhz * 1000u;
    if (gBootDispFloorKhz == 0u && bd > 0u) gBootDispFloorKhz = bd;
    if (gBootDppFloorKhz == 0u && bp > 0u)  gBootDppFloorKhz  = bp;
}

bool native_gate_ready() {
    const NativeS1bState &s1b = native_s1b_state();
    return s1b.gate == rdna4native::kGateOn && s1b.positivePass;
}

kern_return_t map_dalsmc_resp(uint32_t resp) {
    switch (resp) {
    case kRespOk:             return kIOReturnSuccess;
    case kRespFailed:         return kIOReturnError;
    case kRespUnknownCmd:     return kIOReturnUnsupported;
    case kRespRejectedPrereq: return kIOReturnNotReady;
    case kRespRejectedBusy:   return kIOReturnBusy;
    case 0u:                  return kIOReturnTimeout;
    default:                  return kIOReturnInternalError;
    }
}

kern_return_t raw_send_locked(const DeviceContext &dev, uint32_t msg, uint32_t param,
                              uint64_t deadlineUs, DalMsg &m) {
    m = DalMsg {};
    m.msg   = msg;
    m.param = param;

    if (pcie_link_lost(dev)) {
        m.refuse = kRefNoDevice;
        return kIOReturnNotAttached;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        m.refuse = kRefNoDevice;
        return kIOReturnNoDevice;
    }

    // Drain any in-flight DALSMC/DMUB response briefly before refusing on preResp == 0.
    // Fast spin-poll (10 us x 100 = 1 ms) avoids macOS IOSleep(1) timer-coalescing stalls.
    m.preResp = RREG32(dev, respReg);
    if (pcie_check_mmio_val(dev, respReg, m.preResp)) {
        m.refuse = kRefNoDevice;
        return kIOReturnNotAttached;
    }
    if (m.preResp == 0u) {
        constexpr uint64_t kPreDrainBudgetUs = 50000ull;
        const uint64_t drainStart = now_us();
        uint32_t drainIter = 0u;
        while (m.preResp == 0u) {
            const uint64_t now = now_us();
            if (now - drainStart >= kPreDrainBudgetUs) break;
            if (deadlineUs != 0ull && now >= deadlineUs) break;
            if (drainIter < 100u) {
                IODelay(10u);
            } else {
                IOSleep(1u);
            }
            ++drainIter;
            m.preResp = RREG32(dev, respReg);
            if (pcie_check_mmio_val(dev, respReg, m.preResp)) {
                m.refuse = kRefNoDevice;
                return kIOReturnNotAttached;
            }
        }
    }
    if (resp_pre_check(m.preResp) != kAllow) {
        m.refuse = kRefRespZero;
        return kIOReturnNotReady;
    }

    const uint64_t t0 = now_us();
    uint32_t resp = 0u;
    constexpr uint32_t kMaxBusyRetries = 3u;
    for (uint32_t attempt = 0u; attempt <= kMaxBusyRetries; ++attempt) {
        WREG32(dev, respReg, 0u);
        WREG32(dev, argReg,  param);
        WREG32(dev, msgReg,  msg);

        resp = 0u;
        uint32_t pollIter = 0u;
        while (true) {
            resp = RREG32(dev, respReg);
            if (pcie_check_mmio_val(dev, respReg, resp)) {
                m.resp = resp;
                m.refuse = kRefNoDevice;
                m.us = static_cast<uint32_t>(now_us() - t0);
                return kIOReturnNotAttached;
            }
            if (resp != 0u) break;
            const uint64_t now = now_us();
            if (now - t0 >= kRespWaitUs) break;
            if (deadlineUs != 0ull && now >= deadlineUs) break;
            if (pollIter < 100u) {
                IODelay(10u);
            } else {
                IOSleep(1u);
            }
            ++pollIter;
        }
        if (resp != kRespRejectedBusy || attempt == kMaxBusyRetries) {
            break;
        }
        const uint64_t now = now_us();
        if (now - t0 >= kRespWaitUs || (deadlineUs != 0ull && now >= deadlineUs)) {
            break;
        }
        IOSleep(2u);
    }

    m.resp = resp;
    m.arg  = RREG32(dev, argReg);
    m.us   = static_cast<uint32_t>(now_us() - t0);
    return map_dalsmc_resp(resp);
}

struct HardMinOutcome {
    uint32_t      status      = kHmFailed;
    uint32_t      grantArg    = 0u;
    uint32_t      pollUs      = 0u;
    uint32_t      failMsg     = 0u;
    kern_return_t failRc      = kIOReturnSuccess;
    bool          acked       = false;
};

HardMinOutcome send_hardmin_and_poll(const DeviceContext &dev, uint32_t clk, uint32_t mhz,
                                     uint32_t *nmsgOut, DalMsg *lastOut) {
    HardMinOutcome res {};
    DalMsg m {};
    const kern_return_t rc = smu_dal_send(dev, kMsgSetHardMinByFreq, param_hardmin(clk, mhz), &m);
    if (nmsgOut) (*nmsgOut)++;
    if (lastOut) *lastOut = m;

    if (rc == kIOReturnTimeout) {
        res.status  = kHmMailbox;
        res.failMsg = kMsgSetHardMinByFreq;
        res.failRc  = rc;
        return res;
    }
    if (rc != kIOReturnSuccess) {
        res.status  = kHmFailed;
        res.failMsg = kMsgSetHardMinByFreq;
        res.failRc  = rc;
        return res;
    }

    res.acked    = true;
    res.grantArg = m.arg;

    const uint32_t clkBit = 1u << clk;
    const uint64_t tPoll0 = now_us();
    while (true) {
        DalMsg pm {};
        const kern_return_t prc = smu_dal_send(dev, kMsgReturnHardMinStatus, 0u, &pm);
        if (nmsgOut) (*nmsgOut)++;
        if (lastOut) *lastOut = pm;

        res.pollUs = static_cast<uint32_t>(now_us() - tPoll0);
        if (prc == kIOReturnTimeout) {
            res.status  = kHmMailbox;
            res.failMsg = kMsgReturnHardMinStatus;
            res.failRc  = prc;
            return res;
        }
        if (prc != kIOReturnSuccess) {
            res.status  = kHmFailed;
            res.failMsg = kMsgReturnHardMinStatus;
            res.failRc  = prc;
            return res;
        }
        if ((pm.arg & clkBit) != 0u) {
            res.status = kHmOk;
            return res;
        }
        if (now_us() - tPoll0 >= kHardminPollUs) {
            res.status  = kHmPollTimeout;
            res.failMsg = kMsgReturnHardMinStatus;
            res.failRc  = kIOReturnTimeout;
            return res;
        }
        IOSleep(10);
    }
}

void record_baseline(rdna4n_dal_result *out, const Decoded &base) {
    out->vco_khz        = base.vcoKhz;
    out->pll_req        = base.pllRaw;
    out->dentist_before = base.dentRaw;
    out->dfs_before[0]  = base.dispDid;
    out->dfs_before[1]  = base.dppDid;
    out->khz_before[0]  = base.dispKhz;
    out->khz_before[1]  = base.dppKhz;
}

void record_after(rdna4n_dal_result *out, const Decoded &after) {
    out->dentist_after = after.dentRaw;
    out->dfs_after[0]  = after.dispDid;
    out->dfs_after[1]  = after.dppDid;
    out->khz_after[0]  = after.dispKhz;
    out->khz_after[1]  = after.dppKhz;
}

void record_last_msg(rdna4n_dal_result *out, const DalMsg &m) {
    out->last_resp = m.resp;
    out->last_arg  = m.arg;
    out->last_us   = m.us;
}

void apply_latch(rdna4n_dal_result *out, uint32_t verdict) {
    if (is_stop_verdict(verdict)) {
        __atomic_store_n(&gLatched, 1u, __ATOMIC_RELEASE);
        out->latched = 1u;
        out->flags  |= RDNA4N_DAL_F_LATCHED;
    }
    out->verdict = verdict;
}

struct DalOwnerGuard {
    bool owned = false;
    bool acquire() {
        uint32_t expected = kOwnerIdle;
        if (!__atomic_compare_exchange_n(&gOwner, &expected, kOwnerDal, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return false;
        }
        if (rdna4dcn::displayTransitionBusy()) {
            __atomic_store_n(&gOwner, kOwnerIdle, __ATOMIC_RELEASE);
            return false;
        }
        owned = true;
        return true;
    }
    ~DalOwnerGuard() {
        if (owned) {
            __atomic_store_n(&gOwner, kOwnerIdle, __ATOMIC_RELEASE);
        }
    }
};

struct HoldBridgeCtx {
    const DeviceContext *dev = nullptr;
};

uint32_t hold_cb_hard_min(void *ctx, uint32_t clk, uint32_t mhz, bool *acked) {
    auto *hc = static_cast<HoldBridgeCtx *>(ctx);
    const HardMinOutcome r = send_hardmin_and_poll(*hc->dev, clk, mhz, nullptr, nullptr);
    if (acked) *acked = r.acked;
    return r.status;
}

bool hold_cb_decode(void *ctx, Decoded *out) {
    auto *hc = static_cast<HoldBridgeCtx *>(ctx);
    return read_display_clocks(*hc->dev, out);
}

void hold_cb_sleep(void *, uint32_t ms) {
    IOSleep(ms);
}

uint64_t hold_cb_now(void *) {
    return now_us();
}

void hold_cb_latch(void *) {
    __atomic_store_n(&gLatched, 1u, __ATOMIC_RELEASE);
}

void hold_cb_log(void *, uint32_t code, uint32_t a, uint32_t b, uint32_t c) {
    if (code == 1u) {
        DAL_LOG("hold: HELD disp=%u kHz dpp=%u kHz ms=%u", a, b, c);
    } else if (code == 2u) {
        DAL_LOG("hold: RELEASED disp=%u kHz dpp=%u kHz ms=%u", a, b, c);
    } else {
        DAL_LOG("hold: STUCK rc=%u disp=%u kHz dpp=%u kHz", a, b, c);
    }
}

bool is_optional_rejection(uint32_t resp) {
    return resp == kRespFailed || resp == kRespUnknownCmd || resp == kRespRejectedPrereq;
}

bool read_snapshot_refs(const DeviceContext &dev, uint32_t dchubTimerReg,
                        ClockSnapshotReferences &refs) {
    refs = ClockSnapshotReferences {};
    if (dchubTimerReg == 0u || dchubTimerReg == 0xFFFFFFFFu) return false;
    const uint32_t dmuSeg2 = dev.ip.getBase(IPBlock::DMU, 2);
    if (dmuSeg2 != 0u && dmuSeg2 != 0xFFFFFFFFu &&
        dchubTimerReg != dmuSeg2 + kDchubTimerOffset) {
        return false;
    }
    if (!reg_mapped(dev, kRegPllReq) || !reg_mapped(dev, kRegDpRefDfs) ||
        !reg_mapped(dev, dchubTimerReg)) {
        return false;
    }
    const uint32_t pll   = RREG32(dev, kRegPllReq);
    const uint32_t dpref = RREG32(dev, kRegDpRefDfs);
    const uint32_t timer = RREG32(dev, dchubTimerReg);
    if (pll == 0xFFFFFFFFu || dpref == 0xFFFFFFFFu || timer == 0xFFFFFFFFu) return false;
    if (vco_khz(pll) == 0u || !dfs_did_ok(dpref)) return false;
    if ((timer & kDchubTimerEnable) == 0u) return false;

    refs.pllRequest = pll;
    refs.dpRefDfs   = dpref;
    refs.dchubTimer = timer;
    return true;
}

kern_return_t probe_clk_max_mhz_locked(const DeviceContext &dev, uint32_t clkId,
                                       uint64_t deadlineUs, uint32_t *maxMhzOut) {
    if (!maxMhzOut || (clkId != kClkDispclk && clkId != kClkDppclk)) {
        return kIOReturnBadArgument;
    }
    *maxMhzOut = 0u;

    DalMsg cm {};
    const kern_return_t crc = raw_send_locked(
        dev, kMsgGetDpmFreqByIndex, (clkId << 16) | kIndexAll, deadlineUs, cm);
    if (crc != kIOReturnSuccess) {
        return crc;
    }
    const uint32_t count = level_count(cm.arg);
    if (count == 0u || count > kDpmMaxLevels) {
        return kIOReturnError;
    }
    uint32_t maxMhz = 0u;
    uint32_t minMhz = 0u;
    for (uint32_t idx = 0u; idx < count; ++idx) {
        DalMsg lm {};
        const kern_return_t lrc = raw_send_locked(
            dev, kMsgGetDpmFreqByIndex, (clkId << 16) | idx, deadlineUs, lm);
        if (lrc != kIOReturnSuccess) {
            return lrc;
        }
        const uint32_t mhz = level_mhz(lm.arg);
        if (mhz > maxMhz) maxMhz = mhz;
        if (mhz >= 100u && (minMhz == 0u || mhz < minMhz)) minMhz = mhz;
    }
    if (maxMhz == 0u || maxMhz > 10000u) {
        return kIOReturnError;
    }
    if (clkId == kClkDispclk) {
        gMaxDisp = maxMhz;
        if (minMhz > 0u) gMinDisp = minMhz;
    } else if (clkId == kClkDppclk) {
        gMaxDpp = maxMhz;
        if (minMhz > 0u) gMinDpp = minMhz;
    }
    if (gMaxDisp > 0u && gMaxDpp > 0u) gE1bDone = true;
    *maxMhzOut = maxMhz;
    return kIOReturnSuccess;
}

} // namespace

uint32_t dal_gated_level() {
    return read_boot_level_arg();
}

bool dal_busy() {
    return __atomic_load_n(&gOwner, __ATOMIC_ACQUIRE) == kOwnerDal;
}

bool smu_dal_clocks_enabled() {
    return read_boot_level_arg() >= 4u;
}

bool smu_dal_dispclk_lower_enabled() {
    return read_dispclk_lower_enabled();
}

bool smu_dal_requested_display_clocks(uint32_t *dispKhzOut, uint32_t *dppKhzOut) {
    const uint32_t disp = __atomic_load_n(&gReqDispKhz, __ATOMIC_ACQUIRE);
    const uint32_t dpp  = __atomic_load_n(&gReqDppKhz, __ATOMIC_ACQUIRE);
    if (dispKhzOut) *dispKhzOut = disp;
    if (dppKhzOut)  *dppKhzOut  = dpp;
    return disp > 0u && dpp > 0u;
}

bool smu_dal_requested_clocks_satisfy(uint32_t dispClkKhz, uint32_t dppClkKhz) {
    const uint32_t reqDisp = __atomic_load_n(&gReqDispKhz, __ATOMIC_ACQUIRE);
    const uint32_t reqDpp  = __atomic_load_n(&gReqDppKhz, __ATOMIC_ACQUIRE);
    return raise_skip_allowed(reqDisp, reqDpp, dispClkKhz, dppClkKhz);
}

kern_return_t smu_dal_query_clock_max_khz(const DeviceContext &dev, uint32_t clkId,
                                          uint32_t *maxKhzOut) {
    if (!maxKhzOut || (clkId != kClkDispclk && clkId != kClkDppclk)) {
        return kIOReturnBadArgument;
    }
    *maxKhzOut = 0u;
    if (ml_at_interrupt_context()) return kIOReturnNotPermitted;
    if (!dev.smuOnline) return kIOReturnNotReady;

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    uint32_t maxMhz = 0u;
    const uint64_t deadlineUs = now_us() + kSnapshotDeadlineUs;
    const kern_return_t rc = probe_clk_max_mhz_locked(dev, clkId, deadlineUs, &maxMhz);
    if (rc == kIOReturnSuccess) {
        capture_boot_floor_locked(dev, gMaxDisp, gMaxDpp);
        *maxKhzOut = maxMhz * 1000u;
    }
    return rc;
}

kern_return_t smu_dal_set_display_clocks(const DeviceContext &dev,
                                         uint32_t dispClkKhz, uint32_t dppClkKhz,
                                         uint32_t maxDispKhz, uint32_t maxDppKhz,
                                         Decoded *afterOut) {
    if (afterOut) *afterOut = Decoded {};
    if (dispClkKhz == 0u || dppClkKhz == 0u) return kIOReturnBadArgument;
    if (ml_at_interrupt_context()) return kIOReturnNotPermitted;
    if (!dev.smuOnline) return kIOReturnNotReady;

    // Never undercut any active OTG pipe's display clock floor across multi-head topologies.
    clamp_to_active_pipe_floors(dispClkKhz, dppClkKhz);

    if (!smu_dal_clocks_enabled()) {
        Decoded cur {};
        if (read_display_clocks(dev, &cur) && cur.dispKhz >= dispClkKhz && cur.dppKhz >= dppClkKhz) {
            if (afterOut) *afterOut = cur;
            return kIOReturnSuccess;
        }
        DAL_LOG("set_clocks: refused (garnet-dalsmc=0) req disp=%u dpp=%u kHz", dispClkKhz, dppClkKhz);
        return kIOReturnNotPermitted;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    const uint64_t deadlineUs = now_us() + kHardminPollUs;
    uint32_t capDispMhz = maxDispKhz / 1000u;
    uint32_t capDppMhz  = maxDppKhz / 1000u;
    if (capDispMhz == 0u) capDispMhz = gMaxDisp;
    if (capDppMhz == 0u)  capDppMhz  = gMaxDpp;
    if (capDispMhz == 0u) {
        const kern_return_t qrc = probe_clk_max_mhz_locked(dev, kClkDispclk, deadlineUs, &capDispMhz);
        if (qrc != kIOReturnSuccess) return qrc;
    }
    if (capDppMhz == 0u) {
        const kern_return_t qrc = probe_clk_max_mhz_locked(dev, kClkDppclk, deadlineUs, &capDppMhz);
        if (qrc != kIOReturnSuccess) return qrc;
    }

    uint32_t dispMhz = (dispClkKhz + 999u) / 1000u;
    uint32_t dppMhz  = (dppClkKhz + 999u) / 1000u;
    if (dispMhz < 100u) dispMhz = 100u;
    if (dppMhz < 100u)  dppMhz  = 100u;
    if ((capDispMhz > 0u && dispMhz > capDispMhz) || (capDppMhz > 0u && dppMhz > capDppMhz)) {
        DAL_LOG("set_clocks: req disp=%u/%u dpp=%u/%u MHz exceeds DPM cap",
                dispMhz, capDispMhz, dppMhz, capDppMhz);
        return kIOReturnUnsupported;
    }

    capture_boot_floor_locked(dev, capDispMhz, capDppMhz);

    // DCN 4.01 clk_mgr order: raise DISPCLK (clk 6) before DPPCLK (clk 7); when relaxing
    // below our last SMU-requested hard-min, lower DPPCLK (clk 7) before DISPCLK (clk 6).
    // Never latch experiment-only gLatched on a runtime modeset timeout so transient
    // PMFW busy windows cannot permanently brick future DP/HDMI modesets for the boot.
    const uint32_t prevReqDispKhz = __atomic_load_n(&gReqDispKhz, __ATOMIC_ACQUIRE);
    const uint32_t prevReqDppKhz  = __atomic_load_n(&gReqDppKhz, __ATOMIC_ACQUIRE);
    const bool loweringOrder = (prevReqDispKhz > 0u && dispMhz * 1000u < prevReqDispKhz) ||
                               (prevReqDppKhz > 0u && dppMhz * 1000u < prevReqDppKhz);
    const uint32_t clks[2]   = { loweringOrder ? kClkDppclk : kClkDispclk,
                                 loweringOrder ? kClkDispclk : kClkDppclk };
    const uint32_t reqMhz[2] = { loweringOrder ? dppMhz : dispMhz,
                                 loweringOrder ? dispMhz : dppMhz };
    for (uint32_t i = 0u; i < 2u; ++i) {
        DalMsg m {};
        const kern_return_t rc = raw_send_locked(
            dev, kMsgSetHardMinByFreq, param_hardmin(clks[i], reqMhz[i]), deadlineUs, m);
        if (rc == kIOReturnTimeout) {
            DAL_LOG("set_clocks: mailbox timeout clk=%u mhz=%u preResp=0x%x us=%u",
                    clks[i], reqMhz[i], m.preResp, m.us);
            return rc;
        }
        if (rc != kIOReturnSuccess) {
            DAL_LOG("set_clocks: DALSMC rejected clk=%u mhz=%u preResp=0x%x resp=0x%x (%s)",
                    clks[i], reqMhz[i], m.preResp, m.resp, resp_name(m.resp));
            return rc;
        }
        if (loweringOrder) {
            // Fail-closed: record a lowered hard-min immediately on PMFW ACK so a later
            // raise can never skip against a stale higher value.
            if (clks[i] == kClkDispclk) {
                __atomic_store_n(&gReqDispKhz, reqMhz[i] * 1000u, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&gReqDppKhz, reqMhz[i] * 1000u, __ATOMIC_RELEASE);
            }
        }
    }

    const uint32_t wantMask = (1u << kClkDispclk) | (1u << kClkDppclk);
    const uint64_t pollStart = now_us();
    constexpr uint64_t kSetClocksPollUs = 200000ull;
    uint32_t hmPollIter = 0u;
    while (now_us() - pollStart < kSetClocksPollUs) {
        DalMsg pm {};
        const kern_return_t prc = raw_send_locked(dev, kMsgReturnHardMinStatus, 0u, deadlineUs, pm);
        if (prc == kIOReturnTimeout) {
            Decoded afterTo {};
            if (read_display_clocks(dev, &afterTo) &&
                afterTo.dispKhz >= dispClkKhz && afterTo.dppKhz >= dppClkKhz) {
                __atomic_store_n(&gReqDispKhz, dispMhz * 1000u, __ATOMIC_RELEASE);
                __atomic_store_n(&gReqDppKhz, dppMhz * 1000u, __ATOMIC_RELEASE);
                if (afterOut) *afterOut = afterTo;
                DAL_LOG("set_clocks: ReturnHardMinStatus timeout but live DFS satisfied disp=%u dpp=%u kHz",
                        afterTo.dispKhz, afterTo.dppKhz);
                return kIOReturnSuccess;
            }
            DAL_LOG("set_clocks: ReturnHardMinStatus timeout req disp=%u dpp=%u MHz actual disp=%u dpp=%u kHz",
                    dispMhz, dppMhz, afterTo.dispKhz, afterTo.dppKhz);
            return prc;
        }
        if (prc != kIOReturnSuccess) break;
        if ((pm.arg & wantMask) == wantMask) break;
        if (hmPollIter < 20u) {
            IODelay(50u);
        } else {
            IOSleep(2u);
        }
        ++hmPollIter;
    }

    __atomic_store_n(&gReqDispKhz, dispMhz * 1000u, __ATOMIC_RELEASE);
    __atomic_store_n(&gReqDppKhz, dppMhz * 1000u, __ATOMIC_RELEASE);
    Decoded after {};
    (void)read_display_clocks(dev, &after);
    if (afterOut) *afterOut = after;
    DAL_LOG("set_clocks: disp=%u dpp=%u MHz -> actual disp=%u dpp=%u kHz",
            dispMhz, dppMhz, after.dispKhz, after.dppKhz);
    return kIOReturnSuccess;
}

kern_return_t smu_dal_lower_display_clocks_to_floors(const DeviceContext &dev,
                                                     uint32_t maxDispKhz,
                                                     uint32_t maxDppKhz,
                                                     Decoded *afterOut) {
    if (afterOut) *afterOut = Decoded {};
    if (ml_at_interrupt_context()) return kIOReturnNotPermitted;
    if (!dev.smuOnline) return kIOReturnNotReady;
    if (!smu_dal_clocks_enabled()) {
        DAL_LOG("lower_clocks: refused (garnet-dalsmc=0)");
        return kIOReturnNotPermitted;
    }
    if (!smu_dal_dispclk_lower_enabled()) {
        return kIOReturnNotPermitted;
    }
    if (rdna4dcn::displayTransitionBusy()) {
        return kIOReturnBusy;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    if (rdna4dcn::displayTransitionBusy()) return kIOReturnBusy;

    const uint64_t deadlineUs = now_us() + kHardminPollUs;
    uint32_t capDispMhz = maxDispKhz / 1000u;
    uint32_t capDppMhz  = maxDppKhz / 1000u;
    if (capDispMhz == 0u) capDispMhz = gMaxDisp;
    if (capDppMhz == 0u)  capDppMhz  = gMaxDpp;
    if (capDispMhz == 0u) {
        const kern_return_t qrc = probe_clk_max_mhz_locked(dev, kClkDispclk, deadlineUs, &capDispMhz);
        if (qrc != kIOReturnSuccess) return qrc;
    }
    if (capDppMhz == 0u) {
        const kern_return_t qrc = probe_clk_max_mhz_locked(dev, kClkDppclk, deadlineUs, &capDppMhz);
        if (qrc != kIOReturnSuccess) return qrc;
    }

    uint32_t pipesDisp[kMaxClockPipes] = {};
    uint32_t pipesDpp[kMaxClockPipes]  = {};
    snapshot_active_pipe_floors(pipesDisp, pipesDpp);

    const uint32_t reqDispKhz = __atomic_load_n(&gReqDispKhz, __ATOMIC_ACQUIRE);
    const uint32_t reqDppKhz  = __atomic_load_n(&gReqDppKhz, __ATOMIC_ACQUIRE);
    LowerPlan plan = plan_display_clock_lower(
        reqDispKhz, reqDppKhz, pipesDisp, pipesDpp,
        gBootDispFloorKhz, gBootDppFloorKhz, gMinDisp, gMinDpp);
    if (capDispMhz > 0u && plan.targetDispMhz > capDispMhz) plan.targetDispMhz = capDispMhz;
    if (capDppMhz > 0u && plan.targetDppMhz > capDppMhz)   plan.targetDppMhz  = capDppMhz;
    const uint32_t reqDispMhz = reqDispKhz / 1000u;
    const uint32_t reqDppMhz  = reqDppKhz / 1000u;
    plan.lowerDisp = (reqDispMhz > 0u) && (plan.targetDispMhz < reqDispMhz);
    plan.lowerDpp  = (reqDppMhz > 0u) && (plan.targetDppMhz < reqDppMhz);
    if (!plan.lowerDpp && !plan.lowerDisp) {
        if (afterOut) (void)read_display_clocks(dev, afterOut);
        return kIOReturnSuccess;
    }

    // DCN 4.01 clk_mgr lowering order: lower DPPCLK (clk 7) BEFORE DISPCLK (clk 6).
    // Skipping Linux's pre-lower per-pipe DPP DTO reprogramming is valid specifically
    // because Garnet enforces unity DPP DTOs (kDppClkDtoUnit = 0x00ff00ff) on every pipe.
    uint32_t wantMask = 0u;
    if (plan.lowerDpp) {
        DalMsg m {};
        const kern_return_t rc = raw_send_locked(
            dev, kMsgSetHardMinByFreq, param_hardmin(kClkDppclk, plan.targetDppMhz), deadlineUs, m);
        if (rc != kIOReturnSuccess) {
            DAL_LOG("lower_clocks: DPPCLK=%u MHz failed rc=0x%x resp=0x%x (%s)",
                    plan.targetDppMhz, static_cast<unsigned>(rc), m.resp, resp_name(m.resp));
            return rc;
        }
        __atomic_store_n(&gReqDppKhz, plan.targetDppMhz * 1000u, __ATOMIC_RELEASE);
        wantMask |= (1u << kClkDppclk);
    }
    if (plan.lowerDisp) {
        DalMsg m {};
        const kern_return_t rc = raw_send_locked(
            dev, kMsgSetHardMinByFreq, param_hardmin(kClkDispclk, plan.targetDispMhz), deadlineUs, m);
        if (rc != kIOReturnSuccess) {
            DAL_LOG("lower_clocks: DISPCLK=%u MHz failed rc=0x%x resp=0x%x (%s)",
                    plan.targetDispMhz, static_cast<unsigned>(rc), m.resp, resp_name(m.resp));
            return rc;
        }
        __atomic_store_n(&gReqDispKhz, plan.targetDispMhz * 1000u, __ATOMIC_RELEASE);
        wantMask |= (1u << kClkDispclk);
    }

    const uint64_t pollStart = now_us();
    constexpr uint64_t kLowerClocksPollUs = 200000ull;
    uint32_t hmPollIter = 0u;
    while (wantMask != 0u && now_us() - pollStart < kLowerClocksPollUs) {
        DalMsg pm {};
        const kern_return_t prc = raw_send_locked(dev, kMsgReturnHardMinStatus, 0u, deadlineUs, pm);
        if (prc != kIOReturnSuccess) break;
        if ((pm.arg & wantMask) == wantMask) break;
        if (hmPollIter < 20u) {
            IODelay(50u);
        } else {
            IOSleep(2u);
        }
        ++hmPollIter;
    }

    Decoded after {};
    (void)read_display_clocks(dev, &after);
    if (afterOut) *afterOut = after;
    DAL_LOG("lower_clocks: req dpp=%u disp=%u MHz (prev=%u/%u) -> actual disp=%u dpp=%u kHz",
            plan.lowerDpp ? plan.targetDppMhz : reqDppMhz,
            plan.lowerDisp ? plan.targetDispMhz : reqDispMhz,
            reqDppMhz, reqDispMhz, after.dispKhz, after.dppKhz);
    return kIOReturnSuccess;
}

kern_return_t smu_dal_set_pipe_display_clocks(const DeviceContext &dev,
                                              uint32_t otgIdx,
                                              uint32_t dispClkKhz, uint32_t dppClkKhz,
                                              uint32_t maxDispKhz, uint32_t maxDppKhz,
                                              Decoded *afterOut) {
    if (dispClkKhz == 0u || dppClkKhz == 0u) return kIOReturnBadArgument;
    uint32_t prevDisp = 0u;
    uint32_t prevDpp  = 0u;
    if (otgIdx < kMaxClockPipes) {
        prevDisp = __atomic_load_n(&gPipeDispFloorKhz[otgIdx], __ATOMIC_ACQUIRE);
        prevDpp  = __atomic_load_n(&gPipeDppFloorKhz[otgIdx], __ATOMIC_ACQUIRE);
        __atomic_store_n(&gPipeDispFloorKhz[otgIdx], dispClkKhz, __ATOMIC_RELEASE);
        __atomic_store_n(&gPipeDppFloorKhz[otgIdx], dppClkKhz, __ATOMIC_RELEASE);
    }
    const kern_return_t rc = smu_dal_set_display_clocks(
        dev, dispClkKhz, dppClkKhz, maxDispKhz, maxDppKhz, afterOut);
    if (rc != kIOReturnSuccess && otgIdx < kMaxClockPipes) {
        __atomic_store_n(&gPipeDispFloorKhz[otgIdx], prevDisp, __ATOMIC_RELEASE);
        __atomic_store_n(&gPipeDppFloorKhz[otgIdx], prevDpp, __ATOMIC_RELEASE);
    }
    return rc;
}

void smu_dal_record_pipe_display_clocks(uint32_t otgIdx,
                                        uint32_t dispClkKhz, uint32_t dppClkKhz) {
    if (otgIdx >= kMaxClockPipes) return;
    __atomic_store_n(&gPipeDispFloorKhz[otgIdx], dispClkKhz, __ATOMIC_RELEASE);
    __atomic_store_n(&gPipeDppFloorKhz[otgIdx], dppClkKhz, __ATOMIC_RELEASE);
}

void smu_dal_clear_pipe_display_clocks(uint32_t otgIdx) {
    if (otgIdx >= kMaxClockPipes) return;
    __atomic_store_n(&gPipeDispFloorKhz[otgIdx], 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPipeDppFloorKhz[otgIdx], 0u, __ATOMIC_RELEASE);
}

void smu_dal_reset_pipe_display_clocks() {
    for (uint32_t i = 0u; i < kMaxClockPipes; ++i) {
        __atomic_store_n(&gPipeDispFloorKhz[i], 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gPipeDppFloorKhz[i], 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gReqDispKhz, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gReqDppKhz, 0u, __ATOMIC_RELEASE);
    gBootDispFloorKhz = 0u;
    gBootDppFloorKhz  = 0u;
}

kern_return_t smu_dal_send(const DeviceContext &dev, uint32_t msg, uint32_t param, DalMsg *out) {
    DalMsg m {};
    m.msg   = msg;
    m.param = param;

    const uint32_t level = dal_gated_level();
    const uint32_t ref = allow_check(level, msg, param, gMaxDisp, gMaxDpp);
    if (ref != kAllow) {
        m.refuse = ref;
        if (out) *out = m;
        return kIOReturnNotPermitted;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        m.refuse = kRefNoDevice;
        if (out) *out = m;
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) {
        m.refuse = kRefNoLock;
        if (out) *out = m;
        return kIOReturnNoResources;
    }

    const kern_return_t rc = raw_send_locked(dev, msg, param, 0ull, m);
    DAL_LOG("msg=0x%02x param=0x%x preresp=0x%x resp=0x%x (%s) arg=0x%x us=%u",
            m.msg, m.param, m.preResp, m.resp, resp_name(m.resp), m.arg, m.us);
    if (out) *out = m;
    return rc;
}

kern_return_t dal_run_step(const DeviceContext &dev, uint32_t step, rdna4n_dal_result *out) {
    if (step < kE1b || step > kE4 || !out) {
        return kIOReturnBadArgument;
    }

    memset(out, 0, sizeof(*out));
    out->step      = step;
    out->underflow = RDNA4N_DAL_UNDERFLOW_NA;
    out->flags     = RDNA4N_DAL_F_UNDERFLOW_UNREAD | RDNA4N_DAL_F_VUPDATE_UNCOUNTED;

    const bool     nativeOk  = native_gate_ready();
    const uint32_t bootLevel = read_boot_level_arg();
    const uint32_t effLevel  = nativeOk ? bootLevel : 0u;
    const bool     latched   = (__atomic_load_n(&gLatched, __ATOMIC_ACQUIRE) != 0u);
    const bool     busyNow   = (__atomic_load_n(&gOwner, __ATOMIC_ACQUIRE) != kOwnerIdle) ||
                               rdna4dcn::displayTransitionBusy();

    out->level = effLevel;
    if (latched) {
        out->latched = 1u;
        out->flags  |= RDNA4N_DAL_F_LATCHED;
    }

    const uint32_t deny = pre_gate(nativeOk, bootLevel, step, gE1bDone, latched, busyNow);
    if (deny != kDenyNone) {
        out->verdict = kDenied;
        out->deny    = deny;
        return kIOReturnSuccess;
    }

    DalOwnerGuard owner;
    if (!owner.acquire()) {
        out->verdict = kDenied;
        out->deny    = kDenyBusy;
        return kIOReturnSuccess;
    }

    // ---- Step E1b: query-only version and DPM table probe ----
    if (step == kE1b) {
        Decoded base {};
        if (!read_display_clocks(dev, &base) || !baseline_ok(base)) {
            out->verdict = kDenied;
            out->deny    = kDenyBaseline;
            return kIOReturnSuccess;
        }
        record_baseline(out, base);

        auto query = [&](uint32_t msg, uint32_t param, DalMsg &m) -> kern_return_t {
            const kern_return_t rc = smu_dal_send(dev, msg, param, &m);
            out->nmsg++;
            record_last_msg(out, m);
            return rc;
        };

        const uint32_t hdrMsgs[3] = {
            kMsgGetSmuVersion, kMsgGetDriverIfVersion, kMsgGetMsgHeaderVersion
        };
        uint32_t *hdrDst[3] = {
            &out->smu_version, &out->if_version, &out->header_version
        };
        for (int i = 0; i < 3; ++i) {
            DalMsg m {};
            const kern_return_t rc = query(hdrMsgs[i], 0u, m);
            if (rc != kIOReturnSuccess) {
                out->fail_msg = hdrMsgs[i];
                out->rc       = static_cast<uint32_t>(rc);
                apply_latch(out, rc == kIOReturnTimeout ? kTimeout : kRefused);
                return kIOReturnSuccess;
            }
            *hdrDst[i] = m.arg;
        }

        for (uint32_t ci = 0u; ci < 2u; ++ci) {
            const uint32_t clk = (ci == 0u) ? kClkDispclk : kClkDppclk;
            DalMsg cm {};
            const kern_return_t crc = query(kMsgGetDpmFreqByIndex, (clk << 16) | kIndexAll, cm);
            if (crc != kIOReturnSuccess) {
                out->fail_msg = kMsgGetDpmFreqByIndex;
                out->rc       = static_cast<uint32_t>(crc);
                apply_latch(out, crc == kIOReturnTimeout ? kTimeout : kRefused);
                return kIOReturnSuccess;
            }
            if (level_fine_grained(cm.arg)) {
                out->flags |= RDNA4N_DAL_F_FINE_GRAINED;
            }
            const uint32_t count = level_count(cm.arg);
            if (count == 0u || count > kDpmMaxLevels) {
                out->fail_msg = kMsgGetDpmFreqByIndex;
                apply_latch(out, kGlitch);
                return kIOReturnSuccess;
            }
            out->dpm_count[ci] = count;

            uint32_t maxMhz = 0u;
            for (uint32_t idx = 0u; idx < count; ++idx) {
                DalMsg lm {};
                const kern_return_t lrc = query(kMsgGetDpmFreqByIndex, (clk << 16) | idx, lm);
                if (lrc != kIOReturnSuccess) {
                    out->fail_msg = kMsgGetDpmFreqByIndex;
                    out->rc       = static_cast<uint32_t>(lrc);
                    apply_latch(out, lrc == kIOReturnTimeout ? kTimeout : kRefused);
                    return kIOReturnSuccess;
                }
                const uint32_t mhz = level_mhz(lm.arg);
                out->dpm_mhz[ci][idx] = static_cast<uint16_t>(mhz);
                if (mhz > maxMhz) maxMhz = mhz;
            }
            out->dpm_max_mhz[ci] = maxMhz;

            if (ci == 0u) {
                DalMsg dcm {};
                const kern_return_t drc = query(kMsgGetDcModeMaxDpmFreq, clk << 16, dcm);
                out->dc_max_resp = dcm.resp;
                if (drc == kIOReturnTimeout) {
                    out->fail_msg = kMsgGetDcModeMaxDpmFreq;
                    out->rc       = static_cast<uint32_t>(drc);
                    apply_latch(out, kTimeout);
                    return kIOReturnSuccess;
                }
                if (drc == kIOReturnSuccess) {
                    if (dcm.arg >= 20000u) out->flags |= RDNA4N_DAL_F_UNIT_KHZ_SEEN;
                    out->dc_max_mhz[0] = norm_mhz(dcm.arg);
                }
            }
        }

        Decoded after {};
        if (!read_display_clocks(dev, &after) ||
            after.dispDid != base.dispDid || after.dppDid != base.dppDid) {
            record_after(out, after);
            apply_latch(out, kGlitch);
            return kIOReturnSuccess;
        }
        record_after(out, after);

        if (out->dpm_max_mhz[0] < 540u) out->flags |= RDNA4N_DAL_F_LOW_MAX;
        if (out->dpm_max_mhz[0] < 520u) out->flags |= RDNA4N_DAL_F_ODM;

        if (e1b_enables(out->dpm_count[0], out->dpm_max_mhz[0], out->dpm_max_mhz[1])) {
            gE1bDone = true;
            gMaxDisp = out->dpm_max_mhz[0];
            gMaxDpp  = out->dpm_max_mhz[1];
            out->flags |= RDNA4N_DAL_F_E1B_DONE;
        }

        out->verdict = judge_e1b(out->dpm_count[0], out->dpm_max_mhz[0]);
        return kIOReturnSuccess;
    }

    // ---- Steps E2 / E3 / E4: guarded clock raise, dwell, and restore ----
    uint32_t fcRef0 = 0u, fcRef1 = 0u;
    const uint64_t tRef0 = now_us();
    if (!rdna4dcn::dispSamplePrimaryFrameCount(&fcRef0)) {
        out->verdict = kDenied;
        out->deny    = kDenyFrames;
        return kIOReturnSuccess;
    }
    for (int i = 0; i < 10; ++i) IOSleep(200);
    const uint64_t tRef1 = now_us();
    if (!rdna4dcn::dispSamplePrimaryFrameCount(&fcRef1)) {
        out->verdict = kDenied;
        out->deny    = kDenyFrames;
        return kIOReturnSuccess;
    }
    const uint32_t refFrames = frame_delta(fcRef0, fcRef1);
    const uint32_t refMs     = static_cast<uint32_t>((tRef1 - tRef0) / 1000ull);
    if (refFrames == 0u || refMs == 0u) {
        out->verdict = kDenied;
        out->deny    = kDenyFrames;
        return kIOReturnSuccess;
    }

    Decoded base {};
    if (!read_display_clocks(dev, &base) || !baseline_ok(base)) {
        out->verdict = kDenied;
        out->deny    = kDenyBaseline;
        return kIOReturnSuccess;
    }
    record_baseline(out, base);

    const Plan plan = plan_for(step);
    for (uint32_t i = 0u; i < plan.nRaise; ++i) {
        const uint32_t ci = plan.raise[i].clk - kClkDispclk;
        if (ci < 2u) out->target_mhz[ci] = plan.raise[i].mhz;
    }

    // Pre-check allowlist for every planned raise and restore before transmitting.
    for (uint32_t i = 0u; i < plan.nRaise; ++i) {
        const uint32_t clk = plan.raise[i].clk;
        const uint32_t rRaise = allow_check(effLevel, kMsgSetHardMinByFreq,
                                            param_hardmin(clk, plan.raise[i].mhz),
                                            gMaxDisp, gMaxDpp);
        if (rRaise != kAllow) {
            out->verdict = kDenied;
            out->refuse  = rRaise;
            return kIOReturnSuccess;
        }
        const uint32_t rRest = allow_check(effLevel, kMsgSetHardMinByFreq,
                                           param_hardmin(clk, restore_mhz_for(base, clk)),
                                           gMaxDisp, gMaxDpp);
        if (rRest != kAllow) {
            out->verdict = kDenied;
            out->refuse  = rRest;
            return kIOReturnSuccess;
        }
    }

    uint32_t raisedMask  = 0u;
    bool     mailboxDead = false;
    uint32_t verdict     = kPass;
    DalMsg   lastMsg {};

    for (uint32_t i = 0u; i < plan.nRaise; ++i) {
        const uint32_t clk = plan.raise[i].clk;
        const uint32_t ci  = clk - kClkDispclk;
        const HardMinOutcome r = send_hardmin_and_poll(
            dev, clk, plan.raise[i].mhz, &out->nmsg, &lastMsg);
        record_last_msg(out, lastMsg);
        out->hardmin_poll_us = r.pollUs;
        if (r.acked) {
            raisedMask |= (1u << clk);
            if (ci < 2u) out->grant_reply[ci] = r.grantArg;
        }
        if (r.status == kHmMailbox) {
            mailboxDead   = true;
            out->fail_msg = r.failMsg;
            out->rc       = static_cast<uint32_t>(r.failRc);
            verdict       = kTimeout;
            break;
        }
        if (r.status == kHmPollTimeout) {
            out->fail_msg = r.failMsg;
            out->rc       = static_cast<uint32_t>(r.failRc);
            out->flags   |= RDNA4N_DAL_F_POLL_TIMEOUT;
            verdict       = kTimeout;
            break;
        }
        if (r.status != kHmOk) {
            out->fail_msg = r.failMsg;
            out->rc       = static_cast<uint32_t>(r.failRc);
            verdict       = kRefused;
            break;
        }
    }

    Decoded after {};
    if (!mailboxDead && verdict == kPass) {
        if (!read_display_clocks(dev, &after)) {
            verdict = kGlitch;
        } else {
            record_after(out, after);
            verdict = judge_reading(plan, base, after);
        }
    }

    if (verdict == kPass && plan.dwellMs > 0u) {
        uint32_t fcStart = 0u, fcEnd = 0u;
        const uint64_t tDwell0 = now_us();
        if (!rdna4dcn::dispSamplePrimaryFrameCount(&fcStart)) {
            verdict = kGlitch;
        } else {
            out->frame_before = fcStart & 0xFFFFFFu;
            uint32_t lastFrame = fcStart;
            uint64_t lastAdvUs = tDwell0;
            fcEnd = fcStart;

            while ((now_us() - tDwell0) / 1000ull < plan.dwellMs) {
                IOSleep(100);
                uint32_t curFrame = 0u;
                const uint64_t tNow = now_us();
                if (!rdna4dcn::dispSamplePrimaryFrameCount(&curFrame)) {
                    verdict = kGlitch;
                    break;
                }
                fcEnd = curFrame;
                if (frame_delta(lastFrame, curFrame) > 0u) {
                    lastFrame = curFrame;
                    lastAdvUs = tNow;
                } else if (frames_stalled(lastFrame, curFrame,
                                          static_cast<uint32_t>((tNow - lastAdvUs) / 1000ull))) {
                    verdict = kGlitch;
                    break;
                }

                Decoded dCur {};
                if (!read_display_clocks(dev, &dCur)) {
                    verdict = kGlitch;
                    break;
                }
                const uint32_t dv = judge_dwell(plan, base, dCur);
                if (dv != kPass) {
                    verdict = dv;
                    break;
                }
            }

            const uint64_t tDwell1 = now_us();
            out->frame_after = fcEnd & 0xFFFFFFu;
            out->dwell_ms    = static_cast<uint32_t>((tDwell1 - tDwell0) / 1000ull);
            if (verdict == kPass) {
                const uint32_t dwellFrames = frame_delta(fcStart, fcEnd);
                if (!rate_ok(refFrames, refMs, dwellFrames, out->dwell_ms)) {
                    verdict = kGlitch;
                }
            }
        }
    }

    // Restore: reverse order for clocks raised by this step, then any unraised regressed clocks.
    Decoded cur {};
    read_display_clocks(dev, &cur);
    const uint32_t rMask = restore_mask(raisedMask, base, cur);

    if (mailboxDead) {
        out->flags |= RDNA4N_DAL_F_RESTORE_FAILED;
    } else if (rMask != 0u) {
        uint32_t restoreClks[2] = {};
        uint32_t restoreCount = 0u;
        for (int i = static_cast<int>(plan.nRaise) - 1; i >= 0; --i) {
            const uint32_t clk = plan.raise[i].clk;
            if ((raisedMask & (1u << clk)) != 0u) {
                restoreClks[restoreCount++] = clk;
            }
        }
        const uint32_t allClks[2] = { kClkDispclk, kClkDppclk };
        for (uint32_t clk : allClks) {
            if ((rMask & (1u << clk)) != 0u && (raisedMask & (1u << clk)) == 0u) {
                restoreClks[restoreCount++] = clk;
            }
        }

        bool restoreMsgOk = true;
        for (uint32_t k = 0u; k < restoreCount; ++k) {
            const uint32_t clk = restoreClks[k];
            const HardMinOutcome rr = send_hardmin_and_poll(
                dev, clk, restore_mhz_for(base, clk), &out->nmsg, &lastMsg);
            record_last_msg(out, lastMsg);
            if (rr.status == kHmMailbox) {
                restoreMsgOk = false;
                if (out->fail_msg == 0u) {
                    out->fail_msg = rr.failMsg;
                    out->rc       = static_cast<uint32_t>(rr.failRc);
                }
                if (verdict == kPass) verdict = kTimeout;
                break;
            }
            if (rr.status == kHmFailed) {
                restoreMsgOk = false;
                if (out->fail_msg == 0u) {
                    out->fail_msg = rr.failMsg;
                    out->rc       = static_cast<uint32_t>(rr.failRc);
                }
                if (verdict == kPass) verdict = kRefused;
                break;
            }
        }

        Decoded rest {};
        const bool restReadOk = read_display_clocks(dev, &rest);
        if (restReadOk) {
            out->khz_restored[0] = rest.dispKhz;
            out->khz_restored[1] = rest.dppKhz;
        }
        if (restoreMsgOk && restReadOk && restored_ok(base, rest)) {
            out->flags |= RDNA4N_DAL_F_RESTORED;
            if (at_start(base, rest)) {
                out->flags |= RDNA4N_DAL_F_AT_START;
            } else {
                out->flags |= RDNA4N_DAL_F_ABOVE_START;
            }
        } else {
            out->flags |= RDNA4N_DAL_F_RESTORE_FAILED;
            if (verdict == kPass) {
                verdict = (restReadOk && !restored_ok(base, rest)) ? kRegressed : kGlitch;
            }
        }
    }

    apply_latch(out, verdict);
    return kIOReturnSuccess;
}

uint32_t dal_hold_pre() {
    gHold.owner = &gOwner;
    return hold_pre_check(dal_gated_level(),
                          gE1bDone,
                          __atomic_load_n(&gLatched, __ATOMIC_ACQUIRE) != 0u,
                          hold_state_now(gHold),
                          __atomic_load_n(&gOwner, __ATOMIC_ACQUIRE));
}

uint32_t dal_hold_state() {
    return hold_state_now(gHold);
}

uint32_t dal_hold_raise(const DeviceContext &dev, uint32_t needDispKhz, uint32_t needDppKhz,
                        HoldRep *rep, Decoded *after) {
    if (!gE1bDone && dal_gated_level() >= 4u && dev.smuOnline && !ml_at_interrupt_context()) {
        uint32_t dMax = 0u, pMax = 0u;
        (void)smu_dal_query_clock_max_khz(dev, kClkDispclk, &dMax);
        (void)smu_dal_query_clock_max_khz(dev, kClkDppclk, &pMax);
    }
    gHold.owner = &gOwner;
    HoldBridgeCtx ctx { &dev };
    const HoldIo io {
        &ctx, hold_cb_hard_min, hold_cb_decode, hold_cb_sleep,
        hold_cb_now, hold_cb_latch, hold_cb_log
    };
    HoldRep localRep {};
    HoldRep &targetRep = rep ? *rep : localRep;
    return hold_raise(io, gHold, targetRep, dal_gated_level(), gE1bDone,
                      __atomic_load_n(&gLatched, __ATOMIC_ACQUIRE) != 0u,
                      needDispKhz, needDppKhz, after);
}

uint32_t dal_hold_release(const DeviceContext &dev, bool restoreBad, HoldRep *rep) {
    gHold.owner = &gOwner;
    HoldBridgeCtx ctx { &dev };
    const HoldIo io {
        &ctx, hold_cb_hard_min, hold_cb_decode, hold_cb_sleep,
        hold_cb_now, hold_cb_latch, hold_cb_log
    };
    HoldRep localRep {};
    HoldRep &targetRep = rep ? *rep : localRep;
    return hold_release(io, gHold, targetRep, restoreBad);
}

kern_return_t smu_dal_query_clock_snapshot(const DeviceContext &dev,
                                           uint32_t dchubTimerReg,
                                           ClockSnapshot &out) {
    out = ClockSnapshot {};

    if (ml_at_interrupt_context()) {
        return kIOReturnNotPermitted;
    }
    if (!dev.smuOnline) {
        return kIOReturnNotReady;
    }
    const IPVersion gcVer = dev.ip.getVersion(IPBlock::GC);
    if (gcVer.major == 0u) {
        return kIOReturnUnsupported;
    }

    ClockSnapshotReferences refStart {};
    if (!read_snapshot_refs(dev, dchubTimerReg, refStart)) {
        return kIOReturnNotReady;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) {
        return kIOReturnNoResources;
    }

    const uint64_t deadlineUs = now_us() + kSnapshotDeadlineUs;
    ClockSnapshot work {};
    work.references = refStart;
    bool loggedDcSoftSkip = false;

    for (const SnapshotClock &desc : kSnapshotClocks) {
        ClockSnapshotRow &row = work.*(desc.row);
        DalMsg cm {};
        const kern_return_t crc = raw_send_locked(
            dev, kMsgGetDpmFreqByIndex, (desc.id << 16) | kIndexAll, deadlineUs, cm);
        if (crc != kIOReturnSuccess) {
            return crc;
        }

        const bool fine = level_fine_grained(cm.arg);
        const uint32_t count = level_count(cm.arg);
        if (count == 0u || count > kDpmMaxLevels) {
            return kIOReturnError;
        }
        row.rawCount    = cm.arg;
        row.fineGrained = fine;
        row.count       = count;

        for (uint32_t idx = 0u; idx < count; ++idx) {
            DalMsg lm {};
            const kern_return_t lrc = raw_send_locked(
                dev, kMsgGetDpmFreqByIndex, (desc.id << 16) | idx, deadlineUs, lm);
            if (lrc != kIOReturnSuccess) {
                return lrc;
            }
            const uint32_t mhz = level_mhz(lm.arg);
            if (mhz == 0u || mhz > 10000u) {
                return kIOReturnError;
            }
            row.kHz[idx] = mhz * 1000u;
        }

        if (desc.id != kClkDppclk) {
            DalMsg dcm {};
            const kern_return_t drc = raw_send_locked(
                dev, kMsgGetDcModeMaxDpmFreq, desc.id << 16, deadlineUs, dcm);
            if (drc == kIOReturnSuccess) {
                if (dcm.arg > 10000u) {
                    return kIOReturnError;
                }
                row.rawDcMax = dcm.arg;
                row.dcMaxKHz = dcm.arg * 1000u;
            } else if (is_optional_rejection(dcm.resp)) {
                row.rawDcMax = 0u;
                row.dcMaxKHz = 0u;
                if (!loggedDcSoftSkip) {
                    DAL_LOG("snapshot: soft-skipped optional DC cap (clk=%u resp=0x%x)",
                            desc.id, dcm.resp);
                    loggedDcSoftSkip = true;
                }
            } else {
                return drc;
            }
        }
    }

    DalMsg umcMsg {};
    const kern_return_t urc = raw_send_locked(dev, kMsgGetNumUmcChannels, 0u, deadlineUs, umcMsg);
    if (urc == kIOReturnSuccess) {
        if (umcMsg.arg == 0u || umcMsg.arg > 64u) {
            return kIOReturnError;
        }
        work.umcChannels = umcMsg.arg;
    } else if (is_optional_rejection(umcMsg.resp)) {
        work.umcChannels = 0u;
        DAL_LOG("snapshot: soft-skipped optional UMC channel query (resp=0x%x)", umcMsg.resp);
    } else {
        return urc;
    }

    ClockSnapshotReferences refEnd {};
    if (!read_snapshot_refs(dev, dchubTimerReg, refEnd) ||
        refEnd.pllRequest != refStart.pllRequest ||
        refEnd.dpRefDfs   != refStart.dpRefDfs ||
        refEnd.dchubTimer != refStart.dchubTimer) {
        return kIOReturnAborted;
    }

    out = work;
    return kIOReturnSuccess;
}

kern_return_t smu_dal_arm_fams2_subvp(const DeviceContext &dev, uint32_t cabWays) {
    if (!valid_cab_ways(cabWays)) {
        return kIOReturnBadArgument;
    }
    if (ml_at_interrupt_context()) {
        return kIOReturnNotPermitted;
    }
    if (!dev.smuOnline) {
        return kIOReturnNotReady;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) {
        return kIOReturnNoResources;
    }

    struct Cmd { uint32_t msg; uint32_t armParam; uint32_t disarmParam; };
    Cmd cmds[4] {};
    uint32_t nCmd = 0u;
    cmds[nCmd++] = { kMsgSetAlwaysWaitDmcubResp, 1u, 0u };
    cmds[nCmd++] = { kMsgIndicateDrrStatus,      1u, 0u };
    if (cabWays > 0u) {
        cmds[nCmd++] = { kMsgSetCabForUclkPstate, param_cab_for_uclk(cabWays), 0u };
    }
    cmds[nCmd++] = { kMsgSetUclkPstateAllow, 1u, 0u };

    uint32_t sent = 0u;
    for (uint32_t i = 0u; i < nCmd; ++i) {
        DalMsg m {};
        const kern_return_t rc = raw_send_locked(dev, cmds[i].msg, cmds[i].armParam, 0ull, m);
        if (rc != kIOReturnSuccess) {
            if (rc != kIOReturnTimeout) {
                for (int u = static_cast<int>(sent) - 1; u >= 0; --u) {
                    DalMsg um {};
                    const kern_return_t urc = raw_send_locked(
                        dev, cmds[u].msg, cmds[u].disarmParam, 0ull, um);
                    if (urc == kIOReturnTimeout) break;
                }
            }
            return rc;
        }
        sent++;
    }

    return kIOReturnSuccess;
}

kern_return_t smu_dal_disarm_fams2_subvp(const DeviceContext &dev, bool hadCab) {
    if (ml_at_interrupt_context()) {
        return kIOReturnNotPermitted;
    }
    if (!dev.smuOnline) {
        return kIOReturnNotReady;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) {
        return kIOReturnNoResources;
    }

    const uint32_t msgs[4] = {
        kMsgSetAlwaysWaitDmcubResp,
        kMsgIndicateDrrStatus,
        kMsgSetUclkPstateAllow,
        kMsgSetCabForUclkPstate
    };
    const uint32_t count = hadCab ? 4u : 3u;
    kern_return_t firstErr = kIOReturnSuccess;
    for (uint32_t i = 0u; i < count; ++i) {
        DalMsg m {};
        const kern_return_t rc = raw_send_locked(dev, msgs[i], 0u, 0ull, m);
        if (rc != kIOReturnSuccess) {
            if (firstErr == kIOReturnSuccess) firstErr = rc;
            if (rc == kIOReturnTimeout) break;
        }
    }
    return firstErr;
}

kern_return_t smu_dal_set_uclk_pstate_allow(const DeviceContext &dev, bool allow) {
    if (ml_at_interrupt_context()) {
        return kIOReturnNotPermitted;
    }
    if (!dev.smuOnline) {
        return kIOReturnNotReady;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) {
        return kIOReturnNoResources;
    }

    DalMsg m {};
    const kern_return_t rc = raw_send_locked(dev, kMsgSetUclkPstateAllow, allow ? 1u : 0u, 0ull, m);
    if (rc != kIOReturnSuccess) {
        DAL_LOG("set_uclk_pstate_allow(%u) failed rc=0x%x resp=0x%x (%s) preResp=0x%x refuse=%u",
                allow ? 1u : 0u, static_cast<unsigned>(rc), m.resp, resp_name(m.resp),
                m.preResp, m.refuse);
    }
    return rc;
}

kern_return_t smu_dal_set_dcfclk_floor(const DeviceContext &dev, uint32_t mhz,
                                       uint32_t *respOut, uint32_t *appliedMhzOut) {
    if (respOut) *respOut = 0u;
    if (appliedMhzOut) *appliedMhzOut = 0u;
    if (ml_at_interrupt_context()) {
        return kIOReturnNotPermitted;
    }
    if (!dev.smuOnline) {
        return kIOReturnNotReady;
    }
    if (!smu_dal_clocks_enabled()) {
        return kIOReturnNotPermitted;
    }

    uint32_t argReg = 0u, respReg = 0u, msgReg = 0u;
    resolve_mailbox_regs(dev, argReg, respReg, msgReg);
    if (!reg_mapped(dev, argReg) || !reg_mapped(dev, respReg) || !reg_mapped(dev, msgReg)) {
        return kIOReturnNoDevice;
    }

    SmuSeq seq;
    if (!seq.held) {
        return kIOReturnNoResources;
    }

    const uint64_t deadlineUs = now_us() + kHardminPollUs;
    uint32_t reqMhz = (mhz < 100u) ? 100u : mhz;
    uint32_t capDcfMhz = 0u;
    if (probe_clk_max_mhz_locked(dev, kClkDcfclk, deadlineUs, &capDcfMhz) == kIOReturnSuccess &&
        capDcfMhz >= 100u && capDcfMhz <= 3000u && reqMhz > capDcfMhz) {
        reqMhz = capDcfMhz;
    }
    if (appliedMhzOut) *appliedMhzOut = reqMhz;

    DalMsg m {};
    const kern_return_t rc = raw_send_locked(
        dev, kMsgSetHardMinByFreq, param_hardmin(kClkDcfclk, reqMhz), deadlineUs, m);
    if (respOut) *respOut = m.resp;
    if (rc != kIOReturnSuccess) {
        DAL_LOG("set_dcfclk_floor(%u MHz, cap=%u) failed rc=0x%x resp=0x%x (%s) preResp=0x%x refuse=%u",
                reqMhz, capDcfMhz, static_cast<unsigned>(rc), m.resp, resp_name(m.resp),
                m.preResp, m.refuse);
        return rc;
    }

    const uint32_t wantMask = (1u << kClkDcfclk);
    const uint64_t pollStart = now_us();
    constexpr uint64_t kDcfPollUs = 200000ull;
    uint32_t iter = 0u;
    while (now_us() - pollStart < kDcfPollUs) {
        DalMsg pm {};
        const kern_return_t prc = raw_send_locked(dev, kMsgReturnHardMinStatus, 0u, deadlineUs, pm);
        if (prc != kIOReturnSuccess) break;
        if ((pm.arg & wantMask) == wantMask) break;
        if (iter < 20u) {
            IODelay(250u);
        } else {
            IOSleep(1u);
        }
        ++iter;
    }
    DAL_LOG("set_dcfclk_floor(%u MHz, cap=%u) OK resp=0x%x", reqMhz, capDcfMhz, m.resp);
    return kIOReturnSuccess;
}

} // namespace amdgpu
