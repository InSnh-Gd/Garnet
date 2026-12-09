// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbModeset.cpp: DCN 4.01 hardware modeset orchestration
// (DP link/MSA/DSC via dcn41_modeset.h, HDMI 2.0/2.1 via dcn_hdmi_modeset.h,
// DALSMC DISPCLK/DPPCLK caps and hard-min raises, DML2.1 DET/FAMS2/UCLK hook),
// HUBP/CNVC 8/10-bpc plane switching, HDR10 signaling, and VRR/Audio sync.

#include "GarnetPrimaryFramebufferInternal.hpp"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_smu.h"
#include "amd/smu_dal.h"
#include "amd/smu_dal_pure.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dml21_bridge.h"
#include "dcn/dcn41_dml21_soc.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_i2c_aux_xfer.hpp"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn41_uhbr_pure.h"
#include "dcn/GarnetAudioRate.h"
#include "dcn/GarnetDisplayDdc.hpp"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_hdmi_modeset.h"
#include "dcn/dcn_multihead.h"
#include "dcn/dcn_vrr.h"

namespace garnet_primary_fb_internal {

namespace {

rdna4modeset::DegradedLinkCap sDegradedLinkCaps[4] {};

bool uhbr_boot_arg_allowed() {
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-uhbr", &arg, sizeof(arg));
    return rdna4uhbr::boot_arg_enabled(present, arg);
}

rdna4dml::Link dp_rate_to_dml_link(uint8_t rateCode) {
    switch (rateCode) {
    case 0x06u: return rdna4dml::Link::DpRbr;
    case 0x0au: return rdna4dml::Link::DpHbr;
    case 0x14u: return rdna4dml::Link::DpHbr2;
    case 0x1eu: return rdna4dml::Link::DpHbr3;
    case 0x01u: return rdna4dml::Link::DpUhbr10;
    case 0x04u: return rdna4dml::Link::DpUhbr13_5;
    case 0x02u: return rdna4dml::Link::DpUhbr20;
    default:    return rdna4dml::Link::DpHbr2;
    }
}

bool odm_apply_modeset_hook(void *cookie,
                            uint32_t otg,
                            uint32_t primaryPipe,
                            uint32_t partnerPipe,
                            bool enableCombine,
                            uint32_t hActive,
                            uint32_t vActive,
                            bool dscEnabled,
                            uint32_t dscSlicesTotal,
                            uint32_t dscSliceChunkBytes) {
    auto *drv = static_cast<GarnetDriver *>(cookie);
    if (!drv) return false;
    const rdna4multi::OdmCombineRegs regs = rdna4multi::compute_odm_combine_regs(
        otg, primaryPipe, partnerPipe, hActive, vActive, enableCombine,
        dscEnabled, dscSlicesTotal, dscSliceChunkBytes);
    if (!regs.valid) return false;
    return rdna4dcn::applyOdmCombine(drv, regs, /*modeRequired=*/true);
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
    if (us >= 1000u) IOSleep(us / 1000u);
    const uint32_t rem = us % 1000u;
    if (rem > 0u) IODelay(rem);
}

void hw_sleep_ms(void *, uint32_t ms) {
    IOSleep(ms);
}

bool hw_raise_clocks(void *cookie, uint32_t dispClkKhz, uint32_t dppClkKhz) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    if (!c || !c->drv || !c->drv->deviceContext()) return false;
    const auto &dev = *c->drv->deviceContext();
    if (!dev.smuOnline) return false;

    rdna4dal::Decoded after {};
    return amdgpu::smu_dal_set_display_clocks(
               dev, dispClkKhz, dppClkKhz, c->maxDispClkKhz, c->maxDppClkKhz, &after) == kIOReturnSuccess;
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

bool hw_hpo_phy_control(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
                        uint8_t ffePreset, uint8_t hpoInstance) {
    const auto *c = static_cast<const PrimaryHwCookie *>(cookie);
    if (!c || !c->out || !c->out->found) return false;
    rdna4aux::ActiveOutput hpoOut = *c->out;
    hpoOut.isHpo      = true;
    hpoOut.outMux     = rdna4uhbr::kOtgOutMuxHpoDp;
    hpoOut.hpoLinkEnc = hpoInstance & 3u;
    rdna4dpms::DmubCmd cmd {};
    if (!rdna4dpms::build_phy_control_cmd(&cmd, hpoOut, action, rateCode, lanes, ffePreset, 0u, 0u)) {
        return false;
    }
    return rdna4dcn::dmubSubmitRaw(c->drv, cmd.dw);
}

bool hw_wr_azalia(void *, uint32_t seg2Off, uint32_t val) {
    return rdna4dcn::writeAzaliaSeg2(seg2Off, val);
}

uint32_t read_dp_dto_source_clock_khz(const PrimaryHwCookie *cookie) {
    if (!cookie || !cookie->drv) return 0u;
    const uint32_t pll = cookie->drv->mmioRead32(rdna4dal::kRegPllReq);
    const uint32_t dfs = cookie->drv->mmioRead32(rdna4dal::kRegDpRefDfs);
    if (pll == 0xffffffffu || dfs == 0xffffffffu) return 0u;
    const uint32_t vco = rdna4dal::vco_khz(pll);
    if (vco != 0u && rdna4dal::dfs_did_ok(dfs)) {
        return rdna4dal::did_khz(vco, dfs);
    }
    // Firmware leaves CLK0 clear on some boots; DCN 4.x DPREFCLK is 600 MHz.
    return pll == 0u ? 600000u : 0u;
}

} // namespace

void reset_degraded_link_cap(uint32_t aux) {
    if (aux < 4u) sDegradedLinkCaps[aux].reset();
}

rdna4modeset::Hw make_modeset_hw(PrimaryHwCookie *cookie) {
    rdna4modeset::Hw hw {};
    hw.cookie      = cookie;
    hw.rdSeg       = hw_rd_seg;
    hw.wrSeg       = hw_wr_seg;
    hw.raiseClocks   = hw_raise_clocks;
    hw.phyControl    = hw_phy_control;
    hw.hpoPhyControl = hw_hpo_phy_control;
    hw.nowUs         = hw_now_us;
    hw.delayUs     = hw_delay_us;
    hw.auxIo       = rdna4aux::Io{ cookie, hw_rd_seg2, hw_wr_seg2, hw_now_us, hw_delay_us, hw_rd_seg };
    hw.dmubSubmit  = hw_dmub_submit;
    hw.dpRefClkHz  = read_dp_dto_source_clock_khz(cookie) * 1000u;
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
    hw.rdSeg1       = hw_rd_seg1;
    hw.wrSeg1       = hw_wr_seg1;
    hw.rdSeg2       = hw_rd_seg2;
    hw.wrSeg2       = hw_wr_seg2;
    hw.wrAzaliaSeg2 = hw_wr_azalia;
    hw.dpDtoSourceClockKhz = read_dp_dto_source_clock_khz(cookie);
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
        (void)amdgpu::smu_dal_query_clock_max_khz(dev, rdna4dal::kClkDispclk, &dispKhz);
        (void)amdgpu::smu_dal_query_clock_max_khz(dev, rdna4dal::kClkDppclk, &dppKhz);
    }
    if (maxDispKhz) *maxDispKhz = dispKhz;
    if (maxDppKhz)  *maxDppKhz  = dppKhz;
}

} // namespace garnet_primary_fb_internal

using namespace garnet_primary_fb_internal;

void AMDGarnetPrimaryFramebuffer::syncAudioAndVrrLocked(GarnetDriver *driver,
                                                        const rdna4edidmodes::DetailedTiming &timing,
                                                        bool auxAlreadyHeld) {
    if (!driver || !fActiveOutput.found) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    bool audioApplied = false;
    {
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (!txn.ok) return;

        PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-av", fMaxDispClkKhz, fMaxDppClkKhz };
        const rdna4modeset::Hw msHw = make_modeset_hw(&cookie);
        const rdna4audio::AudioHw audHw = make_audio_hw(&cookie);

        rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps, &timing, fActiveOutput.isDp);
        if (fVrr.gateEnabled && fVrr.caps.supported && fActiveOutput.isDp && fActiveOutput.auxValid) {
            const uint8_t auxIdx = static_cast<uint8_t>(fActiveOutput.aux);
            if (!auxAlreadyHeld) {
                rdna4dcn::ScopedAuxExclusive auxTxn(auxIdx);
                if (auxTxn.held()) {
                    rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                    (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
                    rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
                    garnet_ddc_on_modeset_complete(0u);
                } else {
                    RDNA4LOG("primary-fb: VRR apply skipped (AUX%u busy)", auxIdx);
                }
            } else {
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
            }
        } else {
            (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
        }

        rdna4dcn::audioRefreshCapabilities(this, fAudio, fEdid, fEdidLen, fActiveOutput);
        audioApplied = rdna4dcn::audioApply(this, fAudio, audHw, fActiveOutput, timing.pixelClockHz, fTrainedLinkRate);
    }
    if (audioApplied && fAudio.requestedValid) {
        replayCachedAudioRateLocked(&timing);
    }
}

void AMDGarnetPrimaryFramebuffer::teardownAudioAndVrrLocked(GarnetDriver *driver,
                                                            const char *reason,
                                                            bool auxAlreadyHeld) {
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
        if (fActiveOutput.isDp && fActiveOutput.auxValid) {
            const uint8_t auxIdx = static_cast<uint8_t>(fActiveOutput.aux);
            if (!auxAlreadyHeld) {
                rdna4dcn::ScopedAuxExclusive auxTxn(auxIdx);
                if (auxTxn.held()) {
                    rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                    rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
                    rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
                } else {
                    // Always disable OTG DRR and SDPs even if AUX lock is busy.
                    rdna4aux::ActiveOutput noAuxOut = fActiveOutput;
                    noAuxOut.auxValid = false;
                    rdna4dcn::vrrTeardown(this, fVrr, msHw, noAuxOut, vTot, reason);
                }
            } else {
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
            }
        } else {
            rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
        }
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::message(UInt32 type, IOService *provider, void *argument) {
    if (type != kGarnetAudioSetRateMessage) {
        return fbSuperMessage(this, type, provider, argument);
    }
    if (!provider || !provider->getProperty("Garnet,HDAVersion")) {
        return kIOReturnNotPrivileged;
    }
    const auto *req = static_cast<const GarnetAudioRateRequest *>(argument);
    if (!req || req->magic != kGarnetAudioRateMagic ||
        req->version != kGarnetAudioRateVersion || !fFbLock) {
        return kIOReturnBadArgument;
    }
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        return kIOReturnNotReady;
    }
    IOLockLock(fFbLock);
    const bool ok = applyAudioRateLocked(req->sample_rate_hz, req->channels, req->endpoint);
    if (ok) {
        rdna4audio::AudioRateCache cache {};
        if (rdna4audio::recordAudioRateRequest(cache, req->sample_rate_hz,
                                               req->channels, req->endpoint)) {
            fAudio.requestedValid    = cache.valid;
            fAudio.requestedRateHz   = cache.requestedRateHz;
            fAudio.requestedChannels = cache.requestedChannels;
            fAudio.requestedEndpoint = cache.requestedEndpoint;
        }
    }
    IOLockUnlock(fFbLock);
    return ok ? kIOReturnSuccess : kIOReturnNotReady;
}

void AMDGarnetPrimaryFramebuffer::replayCachedAudioRateLocked(
    const rdna4edidmodes::DetailedTiming *overrideTiming) {
    if (!fAudio.requestedValid) return;
    rdna4audio::AudioRateCache cache {};
    cache.valid             = fAudio.requestedValid;
    cache.requestedRateHz   = fAudio.requestedRateHz;
    cache.requestedChannels = fAudio.requestedChannels;
    cache.requestedEndpoint = fAudio.requestedEndpoint;
    if (!rdna4audio::shouldReplayAudioRate(cache, fAudio.gateEnabled, fActiveOutput.found,
                                           fAudio.caps, fAudio.endpoint)) {
        return;
    }
    (void)applyAudioRateLocked(fAudio.requestedRateHz, fAudio.requestedChannels,
                               fAudio.requestedEndpoint, overrideTiming);
}

bool AMDGarnetPrimaryFramebuffer::applyAudioRateLocked(
    uint32_t rate_hz, uint32_t channels, uint32_t endpoint,
    const rdna4edidmodes::DetailedTiming *overrideTiming) {
    if (!fAudio.gateEnabled || !fActiveOutput.found ||
        !fAudio.caps.audioSupported || channels < 2u || channels > 8u ||
        (channels & 1u) != 0u) {
        return false;
    }
    const uint8_t rate_bit = rdna4audio::rateBitForHz(rate_hz);
    if (rate_bit == 0u || (fAudio.caps.lpcmRateMask & rate_bit) == 0u) return false;
    if (endpoint == 0xFFFFFFFFu) endpoint = fAudio.endpoint;
    if (endpoint != fAudio.endpoint || endpoint >= rdna4audio::kMaxAzaliaEndpoints) {
        return false;
    }

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) return false;
    if (rdna4dcn::bind(drv) != 0u) {
        drv->release();
        return false;
    }
    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!txn.ok) {
        drv->release();
        return false;
    }
    rdna4edidmodes::DetailedTiming timing {};
    if (overrideTiming) {
        timing = *overrideTiming;
    } else if (!rdna4fbprimary::modeForId(fModes, fCurrentMode, &timing)) {
        drv->release();
        return false;
    }
    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-audio-rate",
                             fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4audio::AudioHw audHw = make_audio_hw(&cookie);
    rdna4audio::AudioConfig cfg {};
    cfg.sampleRateHz = rate_hz;
    cfg.channels = static_cast<uint8_t>(channels);
    cfg.bitsPerSample = 16u;
    cfg.speakerAlloc = fAudio.caps.speakerAlloc ? fAudio.caps.speakerAlloc : 0x01u;
    cfg.endpoint = endpoint;
    const bool ok = rdna4dcn::audioApply(this, fAudio, audHw, fActiveOutput,
                                         timing.pixelClockHz, fTrainedLinkRate, &cfg);
    drv->release();
    return ok;
}

IOReturn AMDGarnetPrimaryFramebuffer::applyPlaneDepthOnlyLocked(IOIndex depth) {
    rdna4fbprimary::PlaneFormatSpec pf {};
    if (!rdna4fbprimary::planeFormatForDepth(depth, &pf)) return kIOReturnBadArgument;

    if (depth == 1 && !allow30BitLocked()) {
        return kIOReturnUnsupported;
    }

    GarnetDriver *drv = retainOwnerDriver();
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
        rdna4dcn::ScopedDisplayTransition transGuard;
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (txn.ok) {
            rdna4dcn::scanEscapeModeChange("depth-change");
            const uint64_t clearBytes64 =
                (fConsoleRow != 0u && fConsoleH != 0u)
                    ? static_cast<uint64_t>(fConsoleRow) * static_cast<uint64_t>(fConsoleH)
                    : fConsoleLen;
            const uint32_t clearBytes = (clearBytes64 > 0xFFFFFFFFull)
                                            ? 0xFFFFFFFFu
                                            : static_cast<uint32_t>(clearBytes64);
            clearConsoleVram(clearBytes);
            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-depth", fMaxDispClkKhz, fMaxDppClkKhz };
            const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
            if (rdna4modeset::programPlaneFormat(hw, otg, static_cast<int32_t>(depth))) {
                rc = kIOReturnSuccess;
                RDNA4LOG("primary-fb: programmed OTG%u plane depth=%d (hubpFmt=%u cnvcFmt=%u)",
                         otg, static_cast<int>(depth), pf.hubpFmt, pf.cnvcFmt);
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

    GarnetDriver *drv = retainOwnerDriver();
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
    const uint8_t lockedAux = static_cast<uint8_t>(fAuxInst);
    rdna4dcn::ScopedAuxExclusive auxTxn(lockedAux);
    if (!auxTxn.held()) {
        drv->release();
        return kIOReturnBusy;
    }
    const bool vrrAuxHeld = fActiveOutput.isDp && fActiveOutput.auxValid &&
                            (static_cast<uint8_t>(fActiveOutput.aux) == lockedAux);

    const bool allow30 = allow30BitLocked();
    const uint8_t effectiveLinkBpcCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);

    rdna4fbprimary::PixelSpec targetPx {};
    const bool haveTargetPx = rdna4fbprimary::pixelSpecForMode(
        fModes, modeId, depth, /*isSystemAperture=*/true, &targetPx, allow30);
    const uint64_t targetPlaneBytes = haveTargetPx
        ? static_cast<uint64_t>(targetPx.bytesPerRow) * static_cast<uint64_t>(targetPx.activeHeight)
        : 0ull;
    if (!haveTargetPx || targetPx.activeWidth == 0u || targetPx.activeHeight == 0u ||
        (targetPx.bytesPerRow & 3u) != 0u ||
        static_cast<uint64_t>(targetPx.bytesPerRow) < static_cast<uint64_t>(targetPx.activeWidth) * 4ull ||
        targetPlaneBytes == 0ull || targetPlaneBytes > fConsoleLen ||
        static_cast<uint64_t>(targetPx.bytesPerPlane) != targetPlaneBytes) {
        drv->release();
        return kIOReturnUnsupported;
    }
    const uint32_t targetPitchPixels = targetPx.bytesPerRow / 4u;
    const bool allowOdm = rdna4dcn::odmCombineAllowed(/*modeRequired=*/true);
    const bool allowUhbr = uhbr_boot_arg_allowed();
    rdna4modeset::DegradedLinkCap *degradedCap =
        (lockedAux < 4u) ? &sDegradedLinkCaps[lockedAux] : nullptr;
    rdna4modeset::ModePlan prePlan {};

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
        prePlan = rdna4modeset::planMode(
            timing, fDpcdCaps, fMaxDispClkKhz, fMaxDppClkKhz,
            /*allowRetrain=*/true, /*allowDsc=*/true, sinkMaxBpc, effectiveLinkBpcCap,
            allowOdm, allowUhbr, degradedCap);
        if (prePlan.tier == rdna4modeset::LinkTier::Unsupported) {
            RDNA4LOG("primary-fb: DP modeset refused before teardown: unsupported %ux%u@%u.%03uHz pclk=%lluHz",
                     timing.width, timing.height,
                     timing.refreshMilliHz() / 1000u, timing.refreshMilliHz() % 1000u,
                     static_cast<unsigned long long>(timing.pixelClockHz));
            drv->release();
            return kIOReturnUnsupported;
        }
    }

    const bool geomChanged = (targetPx.activeWidth != fConsoleW ||
                              targetPx.activeHeight != fConsoleH ||
                              targetPx.bytesPerRow != fConsoleRow);
    const bool needResizePath = geomChanged || prePlan.useOdmCombine || fOdmCombined;

    // Pre-solve DML2.1 resize/ODM geometry BEFORE scanEscapeModeChange so WindowServer
    // cannot race a scanAcquire() into the gap between scanEscapeModeChange and applyMode.
    struct ModesetDmlScratch {
        rdna4atom::Board        board;
        rdna4dal::ClockSnapshot clocks;
        rdna4dml::Input         input;
        rdna4dml::Result        result;
    };
    ModesetDmlScratch *dml = nullptr;
    bool dmlSolved = false;
    rdna4modeset::ModeGeometry geom {};
    if (fActiveOutput.isDp && needResizePath) {
        dml = static_cast<ModesetDmlScratch *>(IOMalloc(sizeof(ModesetDmlScratch)));
        if (dml) {
            bzero(dml, sizeof(*dml));
            const amdgpu::AsicInfo *asic = amdgpu::asic_current();
            if (asic && asic->id != amdgpu::AsicId::Unknown &&
                drv->validatedAtomBoard(&dml->board) &&
                rdna4dcn::dcn_dal_refresh_clock_snapshot(drv, &dml->clocks) &&
                rdna4dml::prepareSoc(asic->id, dml->board, dml->clocks,
                                     rdna4dml::PowerSource::AC, dml->input.soc)) {
                dml->input.count = 1u;
                dml->input.enableFams2 = false;
                dml->input.enableSubVp = false;
                auto &st = dml->input.streams[0];
                st.hActive = timing.width;
                st.hTotal  = timing.hTotal();
                st.hFront  = timing.hSyncOffset;
                st.hSync   = timing.hSyncWidth;
                st.vActive = timing.height;
                st.vTotal  = timing.vTotal();
                st.vFront  = timing.vSyncOffset;
                st.vSync   = timing.vSyncWidth;
                st.pixelKHz = static_cast<uint32_t>((timing.pixelClockHz + 500ull) / 1000ull);
                st.pitchPixels = rdna4fbprimary::dmlAlignedPitchPixels(targetPitchPixels, timing.width);
                st.link = dp_rate_to_dml_link(prePlan.targetLinkRate);
                st.bpc = prePlan.bpc ? prePlan.bpc : 8u;
                st.lanes = rdna4fbprimary::dmlStreamLanes(true, prePlan.targetLanes);
                st.dscSlices = prePlan.useDsc ? static_cast<uint8_t>(prePlan.dscSlicesH) : 0u;
                st.dscBppX16 = prePlan.useDsc ? static_cast<uint16_t>(prePlan.dscBppX16) : 0u;
                st.cursorWidth = 64u;
                dmlSolved = rdna4dml::solve(dml->input, dml->result) &&
                            dml->result.streams[0].mainHubpRegs[0].valid;
            }
        }
        geom.pitchPixels = targetPitchPixels;
        geom.enableResize = true;
        geom.allowOdmCombine = allowOdm;
        geom.dchubRefClkKhz = (dmlSolved && dml->input.soc.references.dchubRefKHz > 0u)
                                  ? dml->input.soc.references.dchubRefKHz
                                  : 50000u;
        geom.applyOdmHook = odm_apply_modeset_hook;
        geom.applyOdmCookie = drv;
        if (dmlSolved) {
            auto &sr = dml->result.streams[0];
            if (!dml->result.uclkPstateSupported) {
                sr.globalSync.pstateKeepoutStartLines = 0u;
            }
            geom.compbufSegs = dml->result.compbufSegments;
            geom.detSegsPrimary = sr.detSegments[0];
            geom.detSegsPartner = (sr.odmCount >= 2u) ? sr.detSegments[1] : 0u;
            geom.hubpRegsPrimary = &sr.mainHubpRegs[0];
            geom.hubpRegsPartner = (sr.odmCount >= 2u && sr.mainHubpRegs[1].valid) ? &sr.mainHubpRegs[1] : nullptr;
            geom.ttuPrimary = &sr.lumaTtu[0];
            geom.ttuPartner = (sr.odmCount >= 2u) ? &sr.lumaTtu[1] : nullptr;
            geom.globalSync = &sr.globalSync;
        }
    }

    // Disarm FAMS2, cancel any deferred HDR exit timer, and confirm UCLK pinned before touching OTG timing or link state.
    fHdrExitDefer.cancel();
    ++fUclkWatchGeneration;
    if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed) {
        const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) || pinUclkForModesetLocked(drv);
        disarmFams2Locked(drv, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/!pinned);
    } else if (!pinUclkForModesetLocked(drv)) {
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));
        RDNA4LOG("primary-fb: modeset refused: UCLK floor not confirmed");
        drv->release();
        return kIOReturnError;
    }

    // Hold display transition guard + one exclusive display lease from scanEscapeModeChange
    // through console clear and modeset programming so neither rdna4scan nor
    // IOAccelDisplayPipe can race stale-format writes across format/geometry changes.
    rdna4dcn::ScopedDisplayTransition transGuard;
    rdna4_display_txn modeTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!modeTxn.ok) {
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));
        drv->release();
        return kIOReturnBusy;
    }

    rdna4dcn::scanEscapeModeChange("modeset");
    teardownAudioAndVrrLocked(drv, "modeset", vrrAuxHeld);

    const bool needConsoleClear = (depth != fCurrentDepth) ||
                                  (targetPx.activeWidth != fConsoleW ||
                                   targetPx.activeHeight != fConsoleH ||
                                   targetPx.bytesPerRow != fConsoleRow);
    const uint64_t curPlaneBytes = static_cast<uint64_t>(fConsoleRow) * static_cast<uint64_t>(fConsoleH);
    const uint64_t clearBytes64 = (targetPlaneBytes > curPlaneBytes) ? targetPlaneBytes : curPlaneBytes;
    const uint32_t clearBytes = (clearBytes64 > 0xFFFFFFFFull)
                                    ? 0xFFFFFFFFu
                                    : static_cast<uint32_t>(clearBytes64);

    const uint32_t otg = activeOtg();
    const uint32_t refreshMilliHz = timing.refreshMilliHz();
    IOReturn rc = kIOReturnUnsupported;

    if (fActiveOutput.isDp) {
        if (needConsoleClear) {
            clearConsoleVram(clearBytes);
        }
        // Bracket DP AUX so in-flight DDC/CI yields cleanly during link training & modeset.
        rdna4dcn::ddc_aux_set_modeset_active(lockedAux, true);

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

        const int32_t planeDepth = static_cast<int32_t>(depth);
        const rdna4modeset::ApplyResult ar = rdna4modeset::applyMode(
            hw, fActiveOutput, dpcd, timing, fMaxDispClkKhz, fMaxDppClkKhz,
            /*allowRetrain=*/true, /*allowDsc=*/true, forceRetrain,
            fSinkMaxBpc, effectiveLinkBpcCap, planeDepth, needResizePath ? &geom : nullptr,
            allowUhbr, degradedCap);

        if (ar.status == rdna4modeset::kOk && fActiveOutput.auxValid) {
            rdna4aux::DpcdCaps postCaps {};
            if (rdna4aux::readDpcdCaps(hw.auxIo, fActiveOutput.aux, fActiveOutput.hpd, &postCaps) == rdna4aux::kOk &&
                postCaps.valid) {
                fDpcdCaps = postCaps;
            }
        }

        rdna4dcn::ddc_aux_set_modeset_active(lockedAux, false);
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));

        if (ar.status == rdna4modeset::kOk) {
            fLinkBpc         = ar.bpcUsed ? ar.bpcUsed : 8u;
            fTrainedLinkRate = ar.trainedLinkRate ? ar.trainedLinkRate : fDpcdCaps.curLinkBwSet;
            fTrainedLanes    = ar.trainedLanes ? ar.trainedLanes : fDpcdCaps.curLaneCountSet;
            fDscOn           = ((fDpcdCaps.curDscEnable & 1u) != 0u) ||
                               (ar.tierUsed == rdna4modeset::LinkTier::Hbr3_Dsc12) ||
                               (ar.tierUsed == rdna4modeset::LinkTier::Uhbr_Dsc12) ||
                               (ar.dscBppX16 != 0u);
            fDscBppX16       = fDscOn ? ar.dscBppX16 : 0u;
            fOdmCombined     = ar.odmCombined;
            fActiveOutput.isHpo  = ar.uhbrActive;
            fActiveOutput.outMux = ar.uhbrActive ? rdna4uhbr::kOtgOutMuxHpoDp : rdna4uhbr::kOtgOutMuxDio;
            if (ar.uhbrActive) {
                fActiveOutput.hpoStreamEnc = fActiveOutput.otg & 3u;
                fActiveOutput.hpoLinkEnc   = ((fActiveOutput.link < 4u) ? fActiveOutput.link : fActiveOutput.dig) & 3u;
            }
            rc = kIOReturnSuccess;
            RDNA4LOG("primary-fb: DP modeset OK otg=%u %ux%u@%u.%03uHz measured=%umHz bpc=%u rate=%#x lanes=%u dsc=%u odm=%u uhbr=%u fb=%u dml=%u",
                     otg, timing.width, timing.height,
                     refreshMilliHz / 1000u, refreshMilliHz % 1000u, ar.measuredMilliHz,
                     static_cast<unsigned>(fLinkBpc), static_cast<unsigned>(fTrainedLinkRate),
                     static_cast<unsigned>(fTrainedLanes), fDscOn ? 1u : 0u,
                     ar.odmCombined ? 1u : 0u, ar.uhbrActive ? 1u : 0u, ar.fallbackSteps,
                     dmlSolved ? 1u : 0u);
        } else {
            RDNA4LOG("primary-fb: DP modeset FAILED otg=%u %ux%u status=%u rolledBack=%u stage=%s crb=%u dml=%u det=%u/%u compbuf=%u",
                     otg, timing.width, timing.height, ar.status, ar.rolledBack ? 1u : 0u,
                     ar.failedStage ? ar.failedStage : "none", static_cast<unsigned>(ar.crbStatus),
                     dmlSolved ? 1u : 0u, geom.detSegsPrimary, geom.detSegsPartner, geom.compbufSegs);
            rc = (ar.status == rdna4modeset::kUnsupported) ? kIOReturnUnsupported : kIOReturnIOError;
        }
    } else {
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));
        // HDMI 2.0 TMDS / opt-in HDMI 2.1 FRL modeset path via dcn_hdmi_modeset.cpp.
        if (!fHdmiCaps.valid) {
            (void)rdna4hdmiauto::parse_hdmi_cta_caps(fEdid, fEdidLen, &fHdmiCaps);
        }
        const uint8_t wantBpc =
            ((depth == 1 || fHdrRequested) && fSinkMaxBpc >= 10u && effectiveLinkBpcCap >= 10u) ? 10u : 8u;
        const bool wantHdr = rdna4fbprimary::hdr10_preconditions_met(
            fHdr10Gate, fCtaCaps, wantBpc, static_cast<int32_t>(depth), fHdrRequested);

        const rdna4hdmi::HdmiModePlan plan = rdna4dcn::planHdmiRuntimeMode(
            timing, fHdmiCaps, fScdcProbe, wantBpc, wantHdr, /*dscBppX16=*/0u,
            /*allowSdrBpcFallback=*/(depth == 0));
        if (plan.status != rdna4hdmi::HdmiPlanStatus::Ok ||
            !rdna4fbprimary::depth_supported_on_link(static_cast<int32_t>(depth), plan.bpc)) {
            RDNA4LOG("primary-fb: HDMI plan rejected %ux%u@%u.%03uHz depth=%d wantBpc=%u planBpc=%u hdr=%u (planStatus=%u)",
                     timing.width, timing.height, refreshMilliHz / 1000u, refreshMilliHz % 1000u,
                     static_cast<int>(depth), static_cast<unsigned>(wantBpc),
                     static_cast<unsigned>(plan.bpc), wantHdr ? 1u : 0u,
                     static_cast<uint32_t>(plan.status));
            drv->release();
            return kIOReturnUnsupported;
        }
        if (plan.bpc < wantBpc) {
            RDNA4LOG("primary-fb: HDMI SDR %ux%u@%u.%03uHz fell back %u->%u bpc TMDS",
                     timing.width, timing.height, refreshMilliHz / 1000u, refreshMilliHz % 1000u,
                     static_cast<unsigned>(wantBpc), static_cast<unsigned>(plan.bpc));
        }
        if (needConsoleClear) {
            clearConsoleVram(clearBytes);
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
            fOdmCombined = false;
            fHdmiPrior.transport      = plan.transport;
            fHdmiPrior.pixelClockKhz  = plan.pixelClockKhz;
            fHdmiPrior.bpc            = plan.bpc;
            fHdmiPrior.scdcTmdsConfig = plan.scdcTmdsConfig;
            fHdmiPrior.frlRate        = hr.trainedFrlRate;
            fHdmiPrior.scdcPresent    = fHdmiCaps.scdcPresent && fScdcProbe.readable;

            bool planeOk = false;
            rdna4_display_txn pTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (pTxn.ok) {
                PrimaryHwCookie pCookie { drv, &fActiveOutput, "primaryfb-hdmi-depth", fMaxDispClkKhz, fMaxDppClkKhz };
                const rdna4modeset::Hw pHw = make_modeset_hw(&pCookie);
                planeOk = rdna4modeset::programPlaneFormat(pHw, otg, static_cast<int32_t>(depth));
            }
            if (!planeOk) {
                RDNA4LOG("primary-fb: HDMI modeset plane format program failed otg=%u depth=%d",
                         otg, static_cast<int>(depth));
                rc = kIOReturnIOError;
            } else {
                rc = kIOReturnSuccess;
            }
        } else {
            rc = kIOReturnIOError;
        }
    }

    if (rc == kIOReturnSuccess) {
        if (targetPx.activeWidth != fConsoleW || targetPx.activeHeight != fConsoleH ||
            targetPx.bytesPerRow != fConsoleRow) {
            fConsoleW              = targetPx.activeWidth;
            fConsoleH              = targetPx.activeHeight;
            fConsoleRow            = targetPx.bytesPerRow;
            fModes.consoleWidth    = fConsoleW;
            fModes.consoleHeight   = fConsoleH;
            fModes.consoleRowBytes = fConsoleRow;
            const bool drvSynced = drv->updateConsoleGeometry(fConsoleW, fConsoleH, fConsoleRow);
            RDNA4LOG("primary-fb: console geometry updated %ux%u row=%u (aperture=%llu drvSync=%u)",
                     fConsoleW, fConsoleH, fConsoleRow,
                     static_cast<unsigned long long>(fConsoleLen), drvSynced ? 1u : 0u);
        }
        if (refreshMilliHz > 0u) {
            uint32_t period = static_cast<uint32_t>(1000000000ull / static_cast<uint64_t>(refreshMilliHz));
            if (period < 2000u) period = 2000u;
            if (period > 50000u) period = 50000u;
            __atomic_store_n(&fVblPeriodUs, period, __ATOMIC_RELEASE);
        }
        const uint32_t pclkKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ull) / 1000ull);
        __atomic_store_n(&fActivePixClkKhz, pclkKhz, __ATOMIC_RELEASE);
        publishActiveModeDimsLocked(modeId);
    }

    // Release the display lease and transition guard strictly before SMU/DML/audio/VRR policy work.
    modeTxn.release();
    transGuard.release();

    if (rc == kIOReturnSuccess) {
        syncAudioAndVrrLocked(drv, timing, vrrAuxHeld);
        if (!deferPostModePolicy) {
            configureDmlFams2AndDetLocked(drv, &timing, fDscOn);
            updateUclkPolicyLocked(drv, &timing, fDscOn);
        }
    }

    garnet_ddc_on_modeset_complete(0u);
    drv->release();
    return rc;
}

void AMDGarnetPrimaryFramebuffer::syncHdr10SignalingLocked(bool *outHdrChanged, bool *outHdrActive) {
    if (outHdrChanged) *outHdrChanged = false;
    if (outHdrActive) *outHdrActive = fHdrActive;

    const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
    const uint8_t effHdrLinkBpc = (fLinkBpc < colorCap) ? fLinkBpc : colorCap;
    const bool want = rdna4fbprimary::hdr10_preconditions_met(
        fHdr10Gate, fCtaCaps, effHdrLinkBpc, fCurrentDepth, fHdrRequested);
    if (want == fHdrActive && !want) return;

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) return;

    bool hwOk = false;
    if (rdna4dcn::bind(drv) == 0u && fActiveOutput.found) {
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (txn.ok) {
            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-hdr10", fMaxDispClkKhz, fMaxDppClkKhz };
            const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
            if (fActiveOutput.isDp) {
                if (want) {
                    fHdrExitDefer.cancel();
                    bool usedVsc = false;
                    hwOk = rdna4modeset::enterHdr10Signaling(
                        hw, fActiveOutput, fDpcdCaps, fLinkBpc, fHdrMeta, &usedVsc);
                    RDNA4LOG("primary-fb: DP HDR10 enter -> %s (otg=%u bpc=%u vsc=%u)",
                             hwOk ? "OK" : "FAILED", activeOtg(),
                             static_cast<unsigned>(fLinkBpc), usedVsc ? 1u : 0u);
                } else if (fHdrExitTimer && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
                    hwOk = rdna4modeset::beginHdr10Exit(hw, fActiveOutput);
                    if (hwOk) {
                        (void)fHdrExitDefer.arm(fActiveOutput.dig);
                    }
                    RDNA4LOG("primary-fb: DP HDR10 exit (deferred GSP3 off %u ms) -> %s (otg=%u)",
                             fHdrExitDefer.holdMs, hwOk ? "OK" : "FAILED", activeOtg());
                } else {
                    fHdrExitDefer.cancel();
                    hwOk = rdna4modeset::exitHdr10Signaling(hw, fActiveOutput, 0u);
                    RDNA4LOG("primary-fb: DP HDR10 exit (immediate) -> %s (otg=%u)",
                             hwOk ? "OK" : "FAILED", activeOtg());
                }
            } else {
                const uint32_t dig = fActiveOutput.dig;
                hwOk = rdna4hdmi::sync_hdmi_hdr10_signaling(hw, activeOtg(), dig, want, fHdrMeta);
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
    if (GarnetDriver *gDrv = retainOwnerDriver()) {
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

void AMDGarnetPrimaryFramebuffer::syncHdrExitTimer() {
    if (!fFbLock) return;
    IOTimerEventSource *timer = nullptr;
    bool want = false;
    uint32_t holdMs = rdna4modeset::kHdrExitGsp3HoldMs;
    IOLockLock(fFbLock);
    want = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
           !fDpmsBlanked && !fHdrActive && fHdrExitDefer.pending;
    holdMs = fHdrExitDefer.holdMs;
    if (fHdrExitTimer) {
        timer = fHdrExitTimer;
        timer->retain();
    }
    IOLockUnlock(fFbLock);
    if (timer) {
        if (want) (void)timer->setTimeoutMS(holdMs);
        else timer->cancelTimeout();
        timer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::teardownHdrExitTimer() {
    IOTimerEventSource *hdrTimer = nullptr;
    IOWorkLoop *wl = nullptr;
    if (fFbLock) {
        IOLockLock(fFbLock);
        fHdrExitDefer.cancel();
        hdrTimer = fHdrExitTimer;
        fHdrExitTimer = nullptr;
        wl = fWorkLoop;
        if (wl) wl->retain();
        IOLockUnlock(fFbLock);
    } else {
        fHdrExitDefer.cancel();
        hdrTimer = fHdrExitTimer;
        fHdrExitTimer = nullptr;
        wl = fWorkLoop;
        if (wl) wl->retain();
    }
    if (hdrTimer) {
        hdrTimer->cancelTimeout();
        hdrTimer->disable();
        if (wl) wl->removeEventSource(hdrTimer);
        hdrTimer->release();
    }
    if (wl) wl->release();
}

void AMDGarnetPrimaryFramebuffer::hdrExitTimerTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = castPrimaryFb(target);
    if (fb) fb->onHdrExitTimer();
}

void AMDGarnetPrimaryFramebuffer::onHdrExitTimer() {
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fFbLock) return;
    IOLockLock(fFbLock);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t gen = fHdrExitDefer.generation;
    const uint32_t dig = fHdrExitDefer.dig;
    if (fHdrExitDefer.shouldDisable(gen, fActiveOutput.dig, fHdrActive, fDpmsBlanked, stopping)) {
        if (garnet_primary_fb_transitions_blocked()) {
            fHdrExitDefer.cancel();
        } else if (GarnetDriver *drv = retainOwnerDriver()) {
            bool ok = false;
            if (rdna4dcn::bind(drv) == 0u && fActiveOutput.found && fActiveOutput.isDp) {
                rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                if (txn.ok) {
                    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-hdr10-gsp3-off",
                                             fMaxDispClkKhz, fMaxDppClkKhz };
                    const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                    ok = rdna4modeset::finishHdr10ExitGsp3Disable(
                        hw, fActiveOutput.isHpo ? fActiveOutput.hpoStreamEnc : dig, fActiveOutput.isHpo);
                }
            }
            (void)fHdrExitDefer.complete(gen);
            RDNA4LOG("primary-fb: DP HDR10 deferred GSP3 disable -> %s (dig=%u)",
                     ok ? "OK" : "FAILED", dig);
            drv->release();
        }
    }
    IOLockUnlock(fFbLock);
}
