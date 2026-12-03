// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbModeset.cpp: Real DCN 4.01 hardware modeset orchestration
// (DP link/MSA/DSC via dcn41_modeset.h, HDMI 2.0/2.1 via dcn_hdmi_modeset.h,
// DML2.1 SoC/DET solve), atomic HUBP/CNVC 8/10-bpc plane format switching,
// live DP/HDMI HDR10 static metadata & colorimetry signaling, and VRR/Audio
// hardware synchronization.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <string.h>

#include "amd/amdgpu_log.h"
#include "amd/amdgpu_smu.h"
#include "amd/smu_dal.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dml21_bridge.h"
#include "dcn/dcn41_dml21_soc.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_i2c_aux_xfer.hpp"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_hdmi_modeset.h"
#include "dcn/dcn_vrr.h"

namespace garnet_primary_fb_internal {

namespace {

uint32_t hw_rd_seg(void *, uint32_t segIdx, uint32_t off) {
    return rdna4dcn::readSeg(segIdx, off);
}

bool hw_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    return rdna4dcn::writeSegAllowlisted(segIdx, off, val, (c && c->tag) ? c->tag : "primaryfb");
}

uint32_t hw_aux_rd(void *, uint32_t seg2Off) {
    return rdna4dcn::readSeg(2u, seg2Off);
}

bool hw_aux_wr(void *cookie, uint32_t seg2Off, uint32_t val) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    return rdna4dcn::writeSegAllowlisted(2u, seg2Off, val, (c && c->tag) ? c->tag : "primaryfb-aux");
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
    if (!dev.smuOnline) return true; // Keep boot clocks if SMU is offline.
    rdna4dal::HoldRep rep {};
    rdna4dal::Decoded after {};
    const uint32_t rc = amdgpu::dal_hold_raise(dev, dispClkKhz, dppClkKhz, &rep, &after);
    if (rc == 0u) return true;
    // Fallback to direct soft-min DISPCLK/DPPCLK via MP1 SMU if DAL hold is gated off.
    const uint32_t dispMhz = (dispClkKhz + 999u) / 1000u;
    const uint32_t dppMhz  = (dppClkKhz + 999u) / 1000u;
    uint32_t maxDisp = 0u, maxDpp = 0u;
    if (amdgpu::smu_query_dpm_max_mhz(dev, amdgpu::SMUClk::DISPCLK, &maxDisp) && maxDisp >= dispMhz) {
        (void)amdgpu::smu_set_soft_freq_range(dev, amdgpu::SMUClk::DISPCLK, dispMhz, maxDisp);
    }
    if (amdgpu::smu_query_dpm_max_mhz(dev, amdgpu::SMUClk::DPPCLK, &maxDpp) && maxDpp >= dppMhz) {
        (void)amdgpu::smu_set_soft_freq_range(dev, amdgpu::SMUClk::DPPCLK, dppMhz, maxDpp);
    }
    return true;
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
    hw.auxIo       = rdna4aux::Io{ cookie, hw_aux_rd, hw_aux_wr, hw_now_us, hw_delay_us };
    hw.dmubSubmit  = hw_dmub_submit;
    return hw;
}

rdna4ddcpad::DdcPadHw make_ddc_pad_hw(PrimaryHwCookie *cookie) {
    rdna4ddcpad::DdcPadHw hw {};
    hw.cookie  = cookie;
    hw.rdSeg2  = hw_aux_rd;
    hw.wrSeg2  = hw_aux_wr;
    hw.sleepMs = hw_sleep_ms;
    return hw;
}

rdna4audio::AudioHw make_audio_hw(PrimaryHwCookie *cookie) {
    rdna4audio::AudioHw hw {};
    hw.cookie       = cookie;
    hw.rdSeg2       = hw_aux_rd;
    hw.wrSeg2       = hw_aux_wr;
    hw.wrAzaliaSeg2 = hw_wr_azalia;
    return hw;
}

void query_max_display_clocks(GarnetDriver *drv, uint32_t *maxDispKhz, uint32_t *maxDppKhz) {
    uint32_t dispKhz = 1500000u;
    uint32_t dppKhz  = 1500000u;
    if (drv && drv->deviceContext() && drv->deviceContext()->smuOnline) {
        uint32_t dispMhz = 0u, dppMhz = 0u;
        if (amdgpu::smu_query_dpm_max_mhz(*drv->deviceContext(), amdgpu::SMUClk::DISPCLK, &dispMhz) && dispMhz > 0u) {
            dispKhz = dispMhz * 1000u;
        }
        if (amdgpu::smu_query_dpm_max_mhz(*drv->deviceContext(), amdgpu::SMUClk::DPPCLK, &dppMhz) && dppMhz > 0u) {
            dppKhz = dppMhz * 1000u;
        }
    }
    if (maxDispKhz) *maxDispKhz = dispKhz;
    if (maxDppKhz)  *maxDppKhz  = dppKhz;
}

} // namespace garnet_primary_fb_internal

using namespace garnet_primary_fb_internal;

namespace {

rdna4dml::Link dml_link_for_output(const rdna4aux::ActiveOutput &out, uint8_t linkRate) {
    if (!out.isDp) return rdna4dml::Link::HdmiTmds;
    switch (linkRate) {
        case 0x06u: return rdna4dml::Link::DpRbr;
        case 0x0au: return rdna4dml::Link::DpHbr;
        case 0x14u: return rdna4dml::Link::DpHbr2;
        case 0x1eu: return rdna4dml::Link::DpHbr3;
        default:    return rdna4dml::Link::DpHbr2;
    }
}

// Run DML2.1 SoC + single-stream solve (heap-allocated to keep kernel stack tiny)
// and return the recommended DET segments (or 0 if board/clock info unavailable).
uint32_t solve_dml21_det_segments(GarnetDriver *drv, const rdna4aux::ActiveOutput &out,
                                  const rdna4edidmodes::DetailedTiming &t,
                                  uint32_t pitchPx, uint8_t bpc, uint8_t linkRate,
                                  uint8_t lanes, uint8_t dscSlices, uint16_t dscBppX16) {
    rdna4atom::Board board {};
    const amdgpu::AsicInfo *asic = amdgpu::asic_current();
    if (!drv || !asic || !drv->validatedAtomBoard(&board)) return 0u;
    rdna4dal::ClockSnapshot clocks {};
    if (!rdna4dcn::dcn_dal_refresh_clock_snapshot(drv, &clocks)) return 0u;

    auto *in  = static_cast<rdna4dml::Input *>(IOMalloc(sizeof(rdna4dml::Input)));
    auto *res = static_cast<rdna4dml::Result *>(IOMalloc(sizeof(rdna4dml::Result)));
    if (!in || !res) {
        if (in)  IOFree(in, sizeof(rdna4dml::Input));
        if (res) IOFree(res, sizeof(rdna4dml::Result));
        return 0u;
    }
    bzero(in, sizeof(*in));
    bzero(res, sizeof(*res));

    uint32_t detSegs = 0u;
    if (rdna4dml::prepareSoc(asic->id, board, clocks,
                             rdna4dml::PowerSource::AC, in->soc)) {
        in->count = 1u;
        auto &st = in->streams[0];
        st.hActive     = t.width;
        st.hTotal      = static_cast<uint32_t>(t.hTotal());
        st.hFront      = t.hSyncOffset;
        st.hSync       = t.hSyncWidth;
        st.vActive     = t.height;
        st.vTotal      = static_cast<uint32_t>(t.vTotal());
        st.vFront      = t.vSyncOffset;
        st.vSync       = t.vSyncWidth;
        st.pixelKHz    = static_cast<uint32_t>((t.pixelClockHz + 500ull) / 1000ull);
        st.pitchPixels = rdna4fbprimary::dmlAlignedPitchPixels(pitchPx, t.width);
        st.link        = dml_link_for_output(out, linkRate);
        st.bpc         = bpc ? bpc : 8u;
        st.lanes       = rdna4fbprimary::dmlStreamLanes(out.isDp, lanes);
        st.dscSlices   = out.isDp ? dscSlices : 0u;
        st.dscBppX16   = out.isDp ? dscBppX16 : 0u;
        st.cursorWidth = 64u;
        if (rdna4dml::solve(*in, *res) && res->streams[0].detSegments[0] > 0u) {
            detSegs = res->streams[0].detSegments[0];
        }
    }

    IOFree(res, sizeof(rdna4dml::Result));
    IOFree(in, sizeof(rdna4dml::Input));
    return detSegs;
}

} // namespace

void AMDGarnetPrimaryFramebuffer::syncAudioAndVrrLocked(GarnetDriver *driver,
                                                        const rdna4edidmodes::DetailedTiming &timing) {
    if (!driver || !fActiveOutput.found) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!txn.ok) return;

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-av" };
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

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-avoff" };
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

    if (depth == 1) {
        const uint8_t effBpc = rdna4fbprimary::effective30BitLinkBpc(fIsDp, fLinkBpc, fLinkBpcCap);
        if (!rdna4fbprimary::fb30_allowed(fAllow30Bit, fSinkMaxBpc, effBpc)) {
            return kIOReturnUnsupported;
        }
    }

    IOService *svc = garnet_driver_service_retained();
    if (!svc) return kIOReturnNotReady;
    GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
    (void)drv->ensureAwakeForDisplay();

    IOReturn rc = kIOReturnIOError;
    if (rdna4dcn::bind(drv) == 0u) {
        if (!fActiveOutput.found) {
            rdna4aux::ActiveOutput live {};
            (void)detectLiveOutputLocked(drv, &live);
        }
        const uint32_t otg = activeOtg();
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (txn.ok) {
            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-depth" };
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
    svc->release();
    return rc;
}

IOReturn AMDGarnetPrimaryFramebuffer::applyHardwareModeLocked(IODisplayModeID modeId,
                                                              IOIndex depth,
                                                              bool forceRetrain) {
    rdna4edidmodes::DetailedTiming timing {};
    if (!rdna4fbprimary::modeForId(fModes, modeId, &timing)) {
        return kIOReturnBadArgument;
    }

    rdna4fbprimary::PlaneFormatSpec pf {};
    if (!rdna4fbprimary::planeFormatForDepth(depth, &pf)) {
        return kIOReturnBadArgument;
    }

    if (depth == 1) {
        const uint8_t effBpc = rdna4fbprimary::effective30BitLinkBpc(fIsDp, fLinkBpc, fLinkBpcCap);
        if (!rdna4fbprimary::fb30_allowed(fAllow30Bit, fSinkMaxBpc, effBpc)) {
            return kIOReturnUnsupported;
        }
    }

    IOService *svc = garnet_driver_service_retained();
    if (!svc) return kIOReturnNotReady;
    GarnetDriver *drv = static_cast<GarnetDriver *>(svc);

    (void)drv->ensureAwakeForDisplay();
    if (rdna4dcn::bind(drv) != 0u) {
        svc->release();
        return kIOReturnNotReady;
    }

    if (!fActiveOutput.found) {
        rdna4aux::ActiveOutput live {};
        (void)detectLiveOutputLocked(drv, &live);
    }
    if (!fActiveOutput.found) {
        svc->release();
        return kIOReturnNotReady;
    }

    // Restore native scanout console cleanly before altering OTG timing / link state.
    rdna4dcn::scanEscapeModeChange("modeset");
    teardownAudioAndVrrLocked(drv, "modeset");
    (void)pinUclkForModesetLocked(drv);

    const uint32_t otg = activeOtg();
    const uint32_t refreshMilliHz = timing.refreshMilliHz();
    IOReturn rc = kIOReturnUnsupported;
    uint8_t dscSlicesUsed = 0u;

    if (fActiveOutput.isDp) {
        // Bracket DP AUX so in-flight DDC/CI yields cleanly during link training & modeset.
        rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), true);

        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (!txn.ok) {
            rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), false);
            svc->release();
            return kIOReturnBusy;
        }

        PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-modeset" };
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

        uint32_t maxDispKhz = 0u, maxDppKhz = 0u;
        query_max_display_clocks(drv, &maxDispKhz, &maxDppKhz);

        const rdna4modeset::ApplyResult ar = rdna4modeset::applyMode(
            hw, fActiveOutput, dpcd, timing, maxDispKhz, maxDppKhz,
            /*allowRetrain=*/true, /*allowDsc=*/true, forceRetrain,
            fSinkMaxBpc, fLinkBpcCap, static_cast<int32_t>(depth));

        rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), false);

        if (ar.status == rdna4modeset::kOk) {
            fLinkBpc         = ar.bpcUsed ? ar.bpcUsed : fLinkBpc;
            fTrainedLinkRate = ar.trainedLinkRate ? ar.trainedLinkRate : fTrainedLinkRate;
            fTrainedLanes    = ar.trainedLanes ? ar.trainedLanes : fTrainedLanes;
            fDscBppX16       = ar.dscBppX16;
            if (ar.dscBppX16 != 0u) {
                dscSlicesUsed = static_cast<uint8_t>(rdna4modeset::chooseDscSlicesH(timing.width, dpcd, timing.pixelClockHz));
            }
            rc = kIOReturnSuccess;
            RDNA4LOG("primary-fb: DP modeset OK otg=%u %ux%u@%u.%03uHz measured=%umHz bpc=%u rate=%#x lanes=%u dscBppX16=%u",
                     otg, timing.width, timing.height,
                     refreshMilliHz / 1000u, refreshMilliHz % 1000u, ar.measuredMilliHz,
                     static_cast<unsigned>(fLinkBpc), static_cast<unsigned>(fTrainedLinkRate),
                     static_cast<unsigned>(fTrainedLanes), static_cast<unsigned>(fDscBppX16));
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
            svc->release();
            return kIOReturnUnsupported;
        }

        rdna4hdmi::HdmiRoute route {};
        route.otg     = fActiveOutput.otg;
        route.dig     = fActiveOutput.dig;
        route.link    = (fActiveOutput.link < 4u) ? fActiveOutput.link : fActiveOutput.dig;
        route.hpd     = fHpdPin;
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
            fHdmiPrior.transport      = plan.transport;
            fHdmiPrior.pixelClockKhz  = plan.pixelClockKhz;
            fHdmiPrior.bpc            = plan.bpc;
            fHdmiPrior.scdcTmdsConfig = plan.scdcTmdsConfig;
            fHdmiPrior.frlRate        = hr.trainedFrlRate;
            fHdmiPrior.scdcPresent    = fHdmiCaps.scdcPresent && fScdcProbe.readable;

            // Update HUBP/CNVC plane pixel format if depth changed.
            rdna4_display_txn pTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (pTxn.ok) {
                PrimaryHwCookie pCookie { drv, &fActiveOutput, "primaryfb-hdmi-depth" };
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
            fVblPeriodUs = static_cast<uint32_t>(1000000000ull / static_cast<uint64_t>(refreshMilliHz));
            if (fVblPeriodUs < 2000u) fVblPeriodUs = 2000u;
            if (fVblPeriodUs > 50000u) fVblPeriodUs = 50000u;
        }

        // Run DML2.1 SoC solve when AtomBIOS board info is present and apply solved DET budget to active pipe.
        const uint32_t modePitchPx =
            (timing.width == fConsoleW && fConsoleRow / 4u >= timing.width)
                ? (fConsoleRow / 4u)
                : ((timing.width + 63u) & ~63u);
        const uint32_t dmlDet = solve_dml21_det_segments(
            drv, fActiveOutput, timing, modePitchPx, fLinkBpc,
            fTrainedLinkRate, fTrainedLanes, dscSlicesUsed, fDscBppX16);
        if (dmlDet > 0u) {
            configureDetForActivePipe(drv, dmlDet);
        }

        syncAudioAndVrrLocked(drv, timing);
        updateUclkPolicyLocked(drv);
    }

    svc->release();
    return rc;
}

void AMDGarnetPrimaryFramebuffer::syncHdr10SignalingLocked(bool *outHdrChanged, bool *outHdrActive) {
    if (outHdrChanged) *outHdrChanged = false;
    if (outHdrActive) *outHdrActive = fHdrActive;

    const bool want = rdna4fbprimary::hdr10_preconditions_met(
        fHdr10Gate, fCtaCaps, fLinkBpc, fCurrentDepth, fHdrRequested);
    if (want == fHdrActive && !want) return;

    IOService *svc = garnet_driver_service_retained();
    if (!svc) return;
    GarnetDriver *drv = static_cast<GarnetDriver *>(svc);

    bool hwOk = false;
    if (rdna4dcn::bind(drv) == 0u && fActiveOutput.found) {
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (txn.ok) {
            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-hdr10" };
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
                // HDMI CTA-861-G Dynamic Range & Mastering InfoFrame (VPG slot 3) + AVI colorimetry (slot 0).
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
    svc->release();

    if (hwOk && want != fHdrActive) {
        fHdrActive = want;
        if (outHdrChanged) *outHdrChanged = true;
    }
    if (outHdrActive) *outHdrActive = fHdrActive;

    // Enforce HDR10 PQ lock guard on MPCC_OGAM / CM_POST_CSC so SDR gamma never corrupts HDR10 PQ.
    if (IOService *gSvc = garnet_driver_service_retained()) {
        GarnetDriver *gDrv = static_cast<GarnetDriver *>(gSvc);
        if (rdna4dcn::bind(gDrv) == 0u) {
            rdna4_display_txn gTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (gTxn.ok) {
                (void)garnet::dcn::sharedDisplayGammaController().setHdr10Active(activeOtg(), fHdrActive);
            }
        }
        gSvc->release();
    } else {
        (void)garnet::dcn::sharedDisplayGammaController().setHdr10Active(activeOtg(), fHdrActive);
    }
}

#endif /* !GARNET_BOOTKC_LATEBIND */
