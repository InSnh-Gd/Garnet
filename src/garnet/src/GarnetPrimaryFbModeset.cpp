// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbModeset.cpp: DCN 4.01 hardware modeset orchestration
// (DP link/MSA/DSC via dcn41_modeset.h, HDMI 2.0/2.1 via dcn_hdmi_modeset.h,
// DALSMC DISPCLK/DPPCLK caps and hard-min raises, DML2.1 DET/FAMS2/UCLK hook),
// HUBP/CNVC 8/10-bpc plane switching, HDR10 signaling, and VRR/Audio sync.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <string.h>

#include "amd/amdgpu_log.h"
#include "amd/amdgpu_smu.h"
#include "amd/smu_dal.h"
#include "amd/smu_dal_pure.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_i2c_aux_xfer.hpp"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_hdmi_modeset.h"
#include "dcn/dcn_vrr.h"

namespace garnet_primary_fb_internal {

namespace {

bool reg_in_bar5(const amdgpu::DeviceContext &dev, uint32_t regDw) {
    if (!dev.rmmio) return false;
    return (static_cast<uint64_t>(regDw) * 4ull + 4ull) <= dev.rmmioSize;
}

bool dal_mailbox_send(const amdgpu::DeviceContext &dev, uint32_t msg, uint32_t param, uint32_t *outArg) {
    if (!dev.smuOnline || !dev.rmmio) return false;
    const uint32_t mp1Seg1 = dev.ip.getBase(amdgpu::IPBlock::MP1, 1);
    const uint32_t regMsg  = rdna4dal::resolve_reg(mp1Seg1, rdna4dal::kMp1DalMsgOff,  rdna4dal::kRegMsg);
    const uint32_t regArg  = rdna4dal::resolve_reg(mp1Seg1, rdna4dal::kMp1DalArgOff,  rdna4dal::kRegArg);
    const uint32_t regResp = rdna4dal::resolve_reg(mp1Seg1, rdna4dal::kMp1DalRespOff, rdna4dal::kRegResp);
    if (!reg_in_bar5(dev, regMsg) || !reg_in_bar5(dev, regArg) || !reg_in_bar5(dev, regResp)) {
        return false;
    }

    amdgpu::SmuSeq seq;
    if (!seq.held) return false;

    const uint32_t pre = amdgpu::RREG32(dev, regResp);
    if (pre == 0u || pre == 0xFFFFFFFFu) return false;

    amdgpu::WREG32(dev, regResp, 0u);
    amdgpu::WREG32(dev, regArg,  param);
    amdgpu::WREG32(dev, regMsg,  msg);
    (void)amdgpu::RREG32(dev, regMsg);

    for (uint32_t i = 0u; i < 500u; ++i) {
        const uint32_t resp = amdgpu::RREG32(dev, regResp);
        if (resp != 0u) {
            if (outArg) *outArg = amdgpu::RREG32(dev, regArg);
            return resp == rdna4dal::kRespOk;
        }
        IOSleep(1u);
    }
    return false;
}

uint32_t dal_query_clk_max_khz(const amdgpu::DeviceContext &dev, uint32_t clkId) {
    uint32_t arg = 0u;
    if (!dal_mailbox_send(dev, rdna4dal::kMsgGetDpmFreqByIndex,
                          (clkId << 16) | rdna4dal::kIndexAll, &arg)) {
        return 0u;
    }
    const uint32_t count = rdna4dal::level_count(arg);
    if (count == 0u || count > rdna4dal::kDpmMaxLevels) return 0u;
    uint32_t maxMhz = 0u;
    for (uint32_t idx = 0u; idx < count; ++idx) {
        uint32_t val = 0u;
        if (dal_mailbox_send(dev, rdna4dal::kMsgGetDpmFreqByIndex, (clkId << 16) | idx, &val)) {
            const uint32_t mhz = rdna4dal::level_mhz(val);
            if (mhz > maxMhz) maxMhz = mhz;
        }
    }
    return maxMhz * 1000u;
}

bool dal_raise_display_clocks(const amdgpu::DeviceContext &dev, uint32_t dispClkKhz,
                              uint32_t dppClkKhz, uint32_t maxDispKhz, uint32_t maxDppKhz) {
    const uint32_t dispMhz = (dispClkKhz + 999u) / 1000u;
    const uint32_t dppMhz  = (dppClkKhz + 999u) / 1000u;
    if (maxDispKhz > 0u && dispMhz * 1000u > maxDispKhz) return false;
    if (maxDppKhz  > 0u && dppMhz  * 1000u > maxDppKhz)  return false;

    // Raise DISPCLK first, then DPPCLK (DCN 4.01 clk_mgr order).
    if (!dal_mailbox_send(dev, rdna4dal::kMsgSetHardMinByFreq,
                          rdna4dal::param_hardmin(rdna4dal::kClkDispclk, dispMhz), nullptr)) {
        return false;
    }
    if (!dal_mailbox_send(dev, rdna4dal::kMsgSetHardMinByFreq,
                          rdna4dal::param_hardmin(rdna4dal::kClkDppclk, dppMhz), nullptr)) {
        return false;
    }
    const uint32_t wantMask = (1u << rdna4dal::kClkDispclk) | (1u << rdna4dal::kClkDppclk);
    for (uint32_t i = 0u; i < 100u; ++i) {
        uint32_t st = 0u;
        if (dal_mailbox_send(dev, rdna4dal::kMsgReturnHardMinStatus, 0u, &st) &&
            (st & wantMask) == wantMask) {
            return true;
        }
        IOSleep(2u);
    }
    // Both SetHardMinByFreq messages succeeded; return true even if status poll lags.
    return true;
}

uint32_t hw_rd_seg(void *, uint32_t segIdx, uint32_t off) {
    return rdna4dcn::readSeg(segIdx, off);
}

bool hw_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    return rdna4dcn::writeSegAllowlisted(segIdx, off, val, (c && c->tag) ? c->tag : "primaryfb");
}

uint32_t hw_rd_seg1(void *, uint32_t seg1Off) {
    return rdna4dcn::readSeg(1u, seg1Off);
}

bool hw_wr_seg1(void *cookie, uint32_t seg1Off, uint32_t val) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    return rdna4dcn::writeSegAllowlisted(1u, seg1Off, val, (c && c->tag) ? c->tag : "primaryfb-seg1");
}

uint32_t hw_rd_seg2(void *, uint32_t seg2Off) {
    return rdna4dcn::readSeg(2u, seg2Off);
}

bool hw_wr_seg2(void *cookie, uint32_t seg2Off, uint32_t val) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    return rdna4dcn::writeSegAllowlisted(2u, seg2Off, val, (c && c->tag) ? c->tag : "primaryfb-seg2");
}

uint32_t hw_rd_seg3(void *, uint32_t seg3Off) {
    return rdna4dcn::readSeg(3u, seg3Off);
}

bool hw_wr_seg3(void *cookie, uint32_t seg3Off, uint32_t val) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    return rdna4dcn::writeSegAllowlisted(3u, seg3Off, val, (c && c->tag) ? c->tag : "primaryfb-seg3");
}

uint64_t hw_now_us(void *) {
    return fb_now_ns() / 1000ull;
}

void hw_delay_us(void *, uint32_t us) {
    if (us >= 2000u) IOSleep(us / 1000u);
    else IODelay(us);
}

void hw_sleep_ms(void *, uint32_t ms) {
    IOSleep(ms);
}

bool hw_raise_clocks(void *cookie, uint32_t dispClkKhz, uint32_t dppClkKhz) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    if (!c || !c->drv || !c->drv->deviceContext()) return false;
    auto &dev = *c->drv->deviceContext();
    if (!dev.smuOnline) return false;

    rdna4dal::HoldRep rep {};
    rdna4dal::Decoded after {};
    if (amdgpu::dal_hold_raise(dev, dispClkKhz, dppClkKhz, &rep, &after) == 0u) {
        return true;
    }
    return dal_raise_display_clocks(dev, dispClkKhz, dppClkKhz, c->maxDispClkKhz, c->maxDppClkKhz);
}

bool hw_dmub_submit(void *cookie, const uint32_t cmdDwords[16]) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    return rdna4dcn::dmubSubmitRaw(c ? c->drv : nullptr, cmdDwords);
}

bool hw_phy_control(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
                    uint8_t swing, uint8_t preEmph) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    if (!c || !c->out || !c->out->found) return false;
    rdna4dpms::DmubCmd cmd {};
    if (!rdna4dpms::build_phy_control_cmd(&cmd, *c->out, action, rateCode, lanes, swing, preEmph, 0u)) {
        return false;
    }
    return rdna4dcn::dmubSubmitRaw(c->drv, cmd.dw);
}

bool hw_wr_azalia(void *, uint32_t seg2Off, uint32_t val) {
    return rdna4dcn::writeAzaliaSeg2(seg2Off, val);
}

} // namespace

rdna4modeset::Hw make_modeset_hw(PrimaryHwCookie *cookie) {
    rdna4modeset::Hw hw {};
    hw.cookie      = cookie;
    hw.rdSeg       = hw_rd_seg;
    hw.wrSeg       = hw_wr_seg;
    hw.raiseClocks = hw_raise_clocks;
    hw.phyControl  = hw_phy_control;
    hw.nowUs       = hw_now_us;
    hw.delayUs     = hw_delay_us;
    hw.auxIo       = rdna4aux::Io{ cookie, hw_rd_seg2, hw_wr_seg2, hw_now_us, hw_delay_us };
    hw.dmubSubmit  = hw_dmub_submit;
    return hw;
}

rdna4ddcpad::DdcPadHw make_ddc_pad_hw(PrimaryHwCookie *cookie) {
    rdna4ddcpad::DdcPadHw hw {};
    hw.cookie  = cookie;
    hw.rdSeg2  = hw_rd_seg2;
    hw.wrSeg2  = hw_wr_seg2;
    hw.sleepMs = hw_sleep_ms;
    return hw;
}

rdna4audio::AudioHw make_audio_hw(PrimaryHwCookie *cookie) {
    rdna4audio::AudioHw hw {};
    hw.cookie       = cookie;
    hw.rdSeg2       = hw_rd_seg2;
    hw.wrSeg2       = hw_wr_seg2;
    hw.wrAzaliaSeg2 = hw_wr_azalia;
    return hw;
}

rdna4det::Hw make_det_hw(PrimaryHwCookie *cookie) {
    rdna4det::Hw hw {};
    hw.cookie  = cookie;
    hw.rdSeg2  = hw_rd_seg2;
    hw.wrSeg2  = hw_wr_seg2;
    hw.delayUs = hw_delay_us;
    hw.rdSeg1  = hw_rd_seg1;
    hw.wrSeg1  = hw_wr_seg1;
    hw.rdSeg3  = hw_rd_seg3;
    hw.wrSeg3  = hw_wr_seg3;
    return hw;
}

void query_max_display_clocks(GarnetDriver *drv, uint32_t *maxDispKhz, uint32_t *maxDppKhz) {
    uint32_t dispKhz = 0u;
    uint32_t dppKhz  = 0u;
    if (drv && drv->deviceContext() && drv->deviceContext()->smuOnline) {
        const auto &dev = *drv->deviceContext();
        dispKhz = dal_query_clk_max_khz(dev, rdna4dal::kClkDispclk);
        dppKhz  = dal_query_clk_max_khz(dev, rdna4dal::kClkDppclk);
    }
    if (maxDispKhz) *maxDispKhz = dispKhz;
    if (maxDppKhz)  *maxDppKhz  = dppKhz;
}

} // namespace garnet_primary_fb_internal

using namespace garnet_primary_fb_internal;

void AMDGarnetPrimaryFramebuffer::syncAudioAndVrrLocked(GarnetDriver *driver,
                                                        const rdna4edidmodes::DetailedTiming &timing) {
    if (!driver || !fActiveOutput.found) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!txn.ok) return;

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-av", fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4modeset::Hw msHw = make_modeset_hw(&cookie);
    const rdna4audio::AudioHw audHw = make_audio_hw(&cookie);

    rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps, &timing);
    (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);

    rdna4dcn::audioRefreshCapabilities(this, fAudio, fEdid, fEdidLen, fActiveOutput);
    (void)rdna4dcn::audioApply(this, fAudio, audHw, fActiveOutput, timing.pixelClockHz, fTrainedLinkRate);
}

void AMDGarnetPrimaryFramebuffer::teardownAudioAndVrrLocked(GarnetDriver *driver, const char *reason) {
    if (!driver || !fActiveOutput.found) return;
    if (!fAudio.active && !fVrr.active) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!txn.ok) return;

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-avoff", fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4modeset::Hw msHw = make_modeset_hw(&cookie);
    const rdna4audio::AudioHw audHw = make_audio_hw(&cookie);

    if (fAudio.active) {
        rdna4dcn::audioTeardown(this, fAudio, audHw, fActiveOutput, reason);
    }
    if (fVrr.active) {
        rdna4edidmodes::DetailedTiming cur {};
        const uint32_t vTot = rdna4fbprimary::modeForId(fModes, fCurrentMode, &cur)
                                  ? static_cast<uint32_t>(cur.vTotal())
                                  : 0u;
        rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::applyPlaneDepthOnlyLocked(IOIndex depth) {
    rdna4fbprimary::PlaneFormatSpec pf {};
    if (!rdna4fbprimary::planeFormatForDepth(depth, &pf)) return kIOReturnBadArgument;

    if (depth == 1 && !allow30BitLocked()) {
        return kIOReturnUnsupported;
    }

    GarnetDriver *drv = static_cast<GarnetDriver *>(garnet_driver_service_retained());
    if (!drv) return kIOReturnNotReady;
    (void)drv->ensureAwakeForDisplay();

    if (depth == 0 && fHdrActive) {
        bool chg = false, act = false;
        const IOIndex prevDepth = fCurrentDepth;
        fCurrentDepth = 0;
        syncHdr10SignalingLocked(&chg, &act);
        fCurrentDepth = prevDepth;
    }

    IOReturn rc = kIOReturnIOError;
    if (rdna4dcn::bind(drv) == 0u) {
        if (!fActiveOutput.found) {
            rdna4aux::ActiveOutput live {};
            (void)detectLiveOutputLocked(drv, &live);
        }
        const uint32_t otg = activeOtg();
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (txn.ok) {
            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-depth", fMaxDispClkKhz, fMaxDppClkKhz };
            const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
            if (rdna4modeset::programPlaneFormat(hw, otg, static_cast<int32_t>(depth))) {
                rc = kIOReturnSuccess;
                RDNA4LOG("primary-fb: programmed HUBP%u/CNVC%u plane depth=%d (hubpFmt=%u cnvcFmt=%u)",
                         otg, otg, static_cast<int>(depth), pf.hubpFmt, pf.cnvcFmt);
            } else {
                RDNA4LOG("primary-fb: programPlaneFormat(otg=%u depth=%d) FAILED", otg, static_cast<int>(depth));
            }
        } else {
            rc = kIOReturnBusy;
        }
    }
    drv->release();
    return rc;
}

IOReturn AMDGarnetPrimaryFramebuffer::applyHardwareModeLocked(IODisplayModeID modeId,
                                                              IOIndex depth,
                                                              bool forceRetrain,
                                                              bool deferPostModePolicy) {
    rdna4edidmodes::DetailedTiming timing {};
    if (!rdna4fbprimary::modeForId(fModes, modeId, &timing)) {
        return kIOReturnBadArgument;
    }

    rdna4fbprimary::PlaneFormatSpec pf {};
    if (!rdna4fbprimary::planeFormatForDepth(depth, &pf)) {
        return kIOReturnBadArgument;
    }

    if (depth == 1 && !allow30BitLocked()) {
        return kIOReturnUnsupported;
    }

    GarnetDriver *drv = static_cast<GarnetDriver *>(garnet_driver_service_retained());
    if (!drv) return kIOReturnNotReady;

    (void)drv->ensureAwakeForDisplay();
    if (rdna4dcn::bind(drv) != 0u) {
        drv->release();
        return kIOReturnNotReady;
    }

    if (!fActiveOutput.found) {
        rdna4aux::ActiveOutput live {};
        (void)detectLiveOutputLocked(drv, &live);
    }
    if (!fActiveOutput.found) {
        drv->release();
        return kIOReturnNotReady;
    }

    if (fActiveOutput.isDp) {
        if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
            queryClockCapsLocked(drv);
        }
        if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
            RDNA4LOG("primary-fb: DP modeset refused: SMU DAL clock caps unavailable");
            drv->release();
            return kIOReturnNotReady;
        }
        const uint8_t sinkMaxBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
        const rdna4modeset::ModePlan prePlan = rdna4modeset::planMode(
            timing, fDpcdCaps, fMaxDispClkKhz, fMaxDppClkKhz,
            /*allowRetrain=*/true, /*allowDsc=*/true, sinkMaxBpc, fLinkBpcCap);
        if (prePlan.tier == rdna4modeset::LinkTier::Unsupported) {
            RDNA4LOG("primary-fb: DP modeset refused before teardown: unsupported %ux%u@%u.%03uHz pclk=%lluHz",
                     timing.width, timing.height,
                     timing.refreshMilliHz() / 1000u, timing.refreshMilliHz() % 1000u,
                     static_cast<unsigned long long>(timing.pixelClockHz));
            drv->release();
            return kIOReturnUnsupported;
        }
    }

    // Disarm FAMS2 and confirm UCLK pinned before touching OTG timing or link state.
    ++fUclkWatchGeneration;
    if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed) {
        const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) || pinUclkForModesetLocked(drv);
        disarmFams2Locked(drv, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/!pinned);
    } else if (!pinUclkForModesetLocked(drv)) {
        RDNA4LOG("primary-fb: modeset refused: UCLK floor not confirmed");
        drv->release();
        return kIOReturnError;
    }

    rdna4dcn::scanEscapeModeChange("modeset");
    teardownAudioAndVrrLocked(drv, "modeset");

    const uint32_t otg = activeOtg();
    const uint32_t refreshMilliHz = timing.refreshMilliHz();
    IOReturn rc = kIOReturnUnsupported;

    if (fActiveOutput.isDp) {
        // Bracket DP AUX so in-flight DDC/CI yields cleanly during link training & modeset.
        rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), true);

        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (!txn.ok) {
            rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), false);
            drv->release();
            return kIOReturnBusy;
        }

        PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-modeset", fMaxDispClkKhz, fMaxDppClkKhz };
        const rdna4modeset::Hw hw = make_modeset_hw(&cookie);

        rdna4aux::DpcdCaps dpcd = fDpcdCaps;
        if (fActiveOutput.auxValid) {
            rdna4aux::DpcdCaps fresh {};
            if (rdna4aux::readDpcdCaps(hw.auxIo, fActiveOutput.aux, fActiveOutput.hpd, &fresh) == rdna4aux::kOk &&
                fresh.valid) {
                dpcd = fresh;
                fDpcdCaps = fresh;
            }
        }

        const int32_t planeDepth = (depth != fCurrentDepth || depth != 0) ? static_cast<int32_t>(depth) : -1;
        const rdna4modeset::ApplyResult ar = rdna4modeset::applyMode(
            hw, fActiveOutput, dpcd, timing, fMaxDispClkKhz, fMaxDppClkKhz,
            /*allowRetrain=*/true, /*allowDsc=*/true, forceRetrain,
            fSinkMaxBpc, fLinkBpcCap, planeDepth);

        if (ar.status == rdna4modeset::kOk && fActiveOutput.auxValid) {
            rdna4aux::DpcdCaps postCaps {};
            if (rdna4aux::readDpcdCaps(hw.auxIo, fActiveOutput.aux, fActiveOutput.hpd, &postCaps) == rdna4aux::kOk &&
                postCaps.valid) {
                fDpcdCaps = postCaps;
            }
        }

        rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), false);

        if (ar.status == rdna4modeset::kOk) {
            fLinkBpc         = ar.bpcUsed ? ar.bpcUsed : 8u;
            fTrainedLinkRate = ar.trainedLinkRate ? ar.trainedLinkRate : fDpcdCaps.curLinkBwSet;
            fTrainedLanes    = ar.trainedLanes ? ar.trainedLanes : fDpcdCaps.curLaneCountSet;
            fDscOn           = ((fDpcdCaps.curDscEnable & 1u) != 0u) ||
                               (ar.tierUsed == rdna4modeset::LinkTier::Hbr3_Dsc12) ||
                               (ar.dscBppX16 != 0u);
            fDscBppX16       = fDscOn ? ar.dscBppX16 : 0u;
            rc = kIOReturnSuccess;
            RDNA4LOG("primary-fb: DP modeset OK otg=%u %ux%u@%u.%03uHz measured=%umHz bpc=%u rate=%#x lanes=%u dsc=%u",
                     otg, timing.width, timing.height,
                     refreshMilliHz / 1000u, refreshMilliHz % 1000u, ar.measuredMilliHz,
                     static_cast<unsigned>(fLinkBpc), static_cast<unsigned>(fTrainedLinkRate),
                     static_cast<unsigned>(fTrainedLanes), fDscOn ? 1u : 0u);
        } else {
            RDNA4LOG("primary-fb: DP modeset FAILED otg=%u %ux%u status=%u rolledBack=%u",
                     otg, timing.width, timing.height, ar.status, ar.rolledBack ? 1u : 0u);
            rc = (ar.status == rdna4modeset::kUnsupported) ? kIOReturnUnsupported : kIOReturnIOError;
        }
    } else {
        // HDMI 2.0 TMDS / opt-in HDMI 2.1 FRL modeset path via dcn_hdmi_modeset.cpp.
        if (!fHdmiCaps.valid) {
            (void)rdna4hdmiauto::parse_hdmi_cta_caps(fEdid, fEdidLen, &fHdmiCaps);
        }
        const uint8_t wantBpc = (depth == 1 && fSinkMaxBpc >= 10u && fLinkBpcCap >= 10u) ? 10u : 8u;
        const bool wantHdr = rdna4fbprimary::hdr10_preconditions_met(
            fHdr10Gate, fCtaCaps, wantBpc, static_cast<int32_t>(depth), fHdrRequested);

        const rdna4hdmi::HdmiModePlan plan = rdna4dcn::planHdmiRuntimeMode(
            timing, fHdmiCaps, fScdcProbe, wantBpc, wantHdr, /*dscBppX16=*/0u);
        if (plan.status != rdna4hdmi::HdmiPlanStatus::Ok) {
            RDNA4LOG("primary-fb: HDMI plan rejected %ux%u@%u.%03uHz bpc=%u (planStatus=%u)",
                     timing.width, timing.height, refreshMilliHz / 1000u, refreshMilliHz % 1000u,
                     static_cast<unsigned>(wantBpc), static_cast<uint32_t>(plan.status));
            drv->release();
            return kIOReturnUnsupported;
        }

        rdna4hdmi::HdmiRoute route {};
        route.otg     = fActiveOutput.otg;
        route.dig     = fActiveOutput.dig;
        route.link    = (fActiveOutput.link < 4u) ? fActiveOutput.link : fActiveOutput.dig;
        route.hpd     = __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE);
        route.ddcLine = fDdcLine;
        route.pllIdx  = static_cast<uint8_t>(route.link & 3u);

        rdna4hdmi::AviInfoParams avi {};
        avi.encoding    = rdna4hdmi::HdmiPixelEncoding::Rgb444;
        avi.colorimetry = wantHdr ? rdna4hdmi::HdmiColorimetry::Bt2020Rgb
                                  : rdna4hdmi::HdmiColorimetry::DefaultSrgb;
        avi.quantRange  = rdna4hdmi::HdmiQuantRange::Full;

        const rdna4modeset::HdrMeta *hdrPtr = wantHdr ? &fHdrMeta : nullptr;
        const rdna4hdmi::HdmiSwitchResult hr = rdna4dcn::switchHdmiRefreshRate(
            drv, route, timing, plan, fHdmiPrior, avi, hdrPtr);

        if (hr.status == rdna4hdmi::HdmiSwitchStatus::Ok) {
            fLinkBpc = plan.bpc;
            fDscOn   = false;
            fDscBppX16 = 0u;
            fHdmiPrior.transport      = plan.transport;
            fHdmiPrior.pixelClockKhz  = plan.pixelClockKhz;
            fHdmiPrior.bpc            = plan.bpc;
            fHdmiPrior.scdcTmdsConfig = plan.scdcTmdsConfig;
            fHdmiPrior.frlRate        = hr.trainedFrlRate;
            fHdmiPrior.scdcPresent    = fHdmiCaps.scdcPresent && fScdcProbe.readable;

            rdna4_display_txn pTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (pTxn.ok) {
                PrimaryHwCookie pCookie { drv, &fActiveOutput, "primaryfb-hdmi-depth", fMaxDispClkKhz, fMaxDppClkKhz };
                const rdna4modeset::Hw pHw = make_modeset_hw(&pCookie);
                (void)rdna4modeset::programPlaneFormat(pHw, otg, static_cast<int32_t>(depth));
            }
            rc = kIOReturnSuccess;
        } else {
            rc = kIOReturnIOError;
        }
    }

    if (rc == kIOReturnSuccess) {
        if (refreshMilliHz > 0u) {
            uint32_t period = static_cast<uint32_t>(1000000000ull / static_cast<uint64_t>(refreshMilliHz));
            if (period < 2000u) period = 2000u;
            if (period > 50000u) period = 50000u;
            __atomic_store_n(&fVblPeriodUs, period, __ATOMIC_RELEASE);
        }
        const uint32_t pclkKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ull) / 1000ull);
        __atomic_store_n(&fActivePixClkKhz, pclkKhz, __ATOMIC_RELEASE);

        syncAudioAndVrrLocked(drv, timing);
        if (!deferPostModePolicy) {
            configureDmlFams2AndDetLocked(drv, &timing, fDscOn);
            updateUclkPolicyLocked(drv, &timing, fDscOn);
        }
    }

    drv->release();
    return rc;
}

void AMDGarnetPrimaryFramebuffer::syncHdr10SignalingLocked(bool *outHdrChanged, bool *outHdrActive) {
    if (outHdrChanged) *outHdrChanged = false;
    if (outHdrActive) *outHdrActive = fHdrActive;

    const bool want = rdna4fbprimary::hdr10_preconditions_met(
        fHdr10Gate, fCtaCaps, fLinkBpc, fCurrentDepth, fHdrRequested);
    if (want == fHdrActive && !want) return;

    GarnetDriver *drv = static_cast<GarnetDriver *>(garnet_driver_service_retained());
    if (!drv) return;

    bool hwOk = false;
    if (rdna4dcn::bind(drv) == 0u && fActiveOutput.found) {
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (txn.ok) {
            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-hdr10", fMaxDispClkKhz, fMaxDppClkKhz };
            const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
            if (fActiveOutput.isDp) {
                if (want) {
                    bool usedVsc = false;
                    hwOk = rdna4modeset::enterHdr10Signaling(
                        hw, fActiveOutput, fDpcdCaps, fLinkBpc, fHdrMeta, &usedVsc);
                    RDNA4LOG("primary-fb: DP HDR10 enter -> %s (otg=%u bpc=%u vsc=%u)",
                             hwOk ? "OK" : "FAILED", activeOtg(),
                             static_cast<unsigned>(fLinkBpc), usedVsc ? 1u : 0u);
                } else {
                    hwOk = rdna4modeset::exitHdr10Signaling(hw, fActiveOutput);
                    RDNA4LOG("primary-fb: DP HDR10 exit -> %s (otg=%u)",
                             hwOk ? "OK" : "FAILED", activeOtg());
                }
            } else {
                const uint32_t dig = fActiveOutput.dig;
                const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
                rdna4modeset::HdrMeta meta = want ? fHdrMeta : rdna4modeset::HdrMeta{};
                if (!want) {
                    meta.eotf = rdna4modeset::kHdrEotfSdr;
                    meta.metadataType = 0u;
                }
                uint8_t drmPkt[36] {};
                rdna4hdmi::pack_hdmi_hdr_infoframe(meta, drmPkt);
                uint8_t aviPkt[36] {};
                rdna4hdmi::AviInfoParams avi {};
                avi.encoding    = rdna4hdmi::HdmiPixelEncoding::Rgb444;
                avi.colorimetry = want ? rdna4hdmi::HdmiColorimetry::Bt2020Rgb
                                       : rdna4hdmi::HdmiColorimetry::DefaultSrgb;
                avi.quantRange  = rdna4hdmi::HdmiQuantRange::Full;
                rdna4hdmi::pack_hdmi_avi_infoframe(avi, aviPkt);

                const bool aviOk = rdna4modeset::uploadVpgGenericPacket(hw, dig, rdna4hdmi::kVpgSlotAvi, aviPkt);
                const bool drmOk = rdna4modeset::uploadVpgGenericPacket(hw, dig, rdna4hdmi::kVpgSlotHdrSmd, drmPkt);
                const uint32_t gen0 = hw.rdSeg(hw.cookie, 2u, rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 + db);
                if (aviOk && drmOk && gen0 != 0xFFFFFFFFu) {
                    const uint32_t hdrBits = rdna4hdmi::kHdmiGen3SendBit | rdna4hdmi::kHdmiGen3ContBit;
                    const uint32_t aviBits = rdna4hdmi::kHdmiGen0SendBit | rdna4hdmi::kHdmiGen0ContBit;
                    const uint32_t nextGen0 = want ? (gen0 | aviBits | hdrBits)
                                                   : ((gen0 | aviBits) & ~hdrBits);
                    hwOk = hw.wrSeg(hw.cookie, 2u, rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 + db, nextGen0);
                }
                RDNA4LOG("primary-fb: HDMI HDR10 %s -> %s (otg=%u dig=%u)",
                         want ? "enter" : "exit", hwOk ? "OK" : "FAILED", activeOtg(), dig);
            }
        }
    }
    drv->release();

    if (hwOk && want != fHdrActive) {
        fHdrActive = want;
        if (outHdrChanged) *outHdrChanged = true;
    }
    if (outHdrActive) *outHdrActive = fHdrActive;

    // Enforce HDR10 PQ lock guard on MPCC_OGAM / CM_POST_CSC so SDR gamma never corrupts HDR10 PQ.
    if (GarnetDriver *gDrv = static_cast<GarnetDriver *>(garnet_driver_service_retained())) {
        if (rdna4dcn::bind(gDrv) == 0u) {
            rdna4_display_txn gTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (gTxn.ok) {
                (void)garnet::dcn::sharedDisplayGammaController().setHdr10Active(activeOtg(), fHdrActive);
            }
        }
        gDrv->release();
    } else {
        (void)garnet::dcn::sharedDisplayGammaController().setHdr10Active(activeOtg(), fHdrActive);
    }
}

#endif /* !GARNET_BOOTKC_LATEBIND */
