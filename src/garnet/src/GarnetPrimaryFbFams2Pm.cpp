// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbFams2Pm.cpp: Multi-pipe DET expansion (parameterized by
// fVblOtg), FAMS2/SubVP disarm on sleep/fault, UCLK pinning + watchdog timer,
// real DCN 4.01 DP/HDMI hardware DPMS blank/unblank (dcn41_dpms_pure.h),
// F1A idle-sleep assertion, and S3 sleep/wake hooks with zero-fbLock
// GarnetDisplayDdc suspend/resume calls.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>

#include "amd/amdgpu_log.h"
#include "amd/amdgpu_smu.h"
#include "amd/garnet_s3_driver_pure.h"
#include "amd/garnet_s3_pm_pure.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_fams2_runtime.h"
#include "dcn/dcn41_i2c_aux_xfer.hpp"

using namespace garnet_primary_fb_internal;

namespace {

struct DetCookie {
    GarnetDriver *drv;
    uint32_t      seg2;
};

rdna4det::Hw make_det_hw(DetCookie *cookie) {
    rdna4det::Hw hw {};
    hw.cookie = cookie;
    hw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t {
        const auto *dc = static_cast<const DetCookie *>(c);
        return dc && dc->drv ? dc->drv->mmioRead32(dc->seg2 + off) : 0xFFFFFFFFu;
    };
    hw.wrSeg2 = [](void *c, uint32_t off, uint32_t v) -> bool {
        const auto *dc = static_cast<const DetCookie *>(c);
        if (!dc || !dc->drv) return false;
        dc->drv->mmioWrite32(dc->seg2 + off, v);
        return true;
    };
    hw.delayUs = [](void *, uint32_t us) { IODelay(us); };
    return hw;
}

uint32_t resolve_dmu_seg2(GarnetDriver *driver) {
    auto *dev = driver ? driver->deviceContext() : nullptr;
    if (dev && dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)) {
        return dev->ip.getBase(amdgpu::IPBlock::DMU, 2);
    }
    return rdna4aux::kDefaultDmuSeg2Base;
}

} // namespace

void AMDGarnetPrimaryFramebuffer::configureDetForActivePipe(GarnetDriver *driver, uint32_t targetDetSegs) {
    if (!driver || !driver->deviceContext() || !driver->deviceContext()->rmmio) return;
    const uint32_t dmuSeg2 = resolve_dmu_seg2(driver);
    const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);

    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!txn.ok) return;

    const uint32_t segs = rdna4fbprimary::dmlSinglePipeDetTarget(
        targetDetSegs, /*defaultSegs=*/6u, rdna4det::kTargetDet0Segs);
    DetCookie cookie { driver, dmuSeg2 };
    const rdna4det::Hw hw = make_det_hw(&cookie);
    (void)rdna4det::expand_single_pipe_det(hw, otg, segs);
}

bool AMDGarnetPrimaryFramebuffer::pinUclkForModesetLocked(GarnetDriver *driver) {
    if (!driver || !driver->deviceContext() || !driver->deviceContext()->smuOnline) return false;
    if (fUclkPinned) return true;
    uint32_t maxUclk = 0u;
    if (!amdgpu::smu_query_dpm_max_mhz(*driver->deviceContext(), amdgpu::PPCLK::UCLK, &maxUclk) ||
        maxUclk == 0u) {
        return false;
    }
    if (amdgpu::smu_set_soft_freq_range(*driver->deviceContext(), amdgpu::PPCLK::UCLK, maxUclk, maxUclk) ==
        kIOReturnSuccess) {
        fUclkPinned = true;
        return true;
    }
    return false;
}

void AMDGarnetPrimaryFramebuffer::updateUclkPolicyLocked(GarnetDriver *driver) {
    if (!driver || !driver->deviceContext() || !driver->deviceContext()->smuOnline) return;
    const bool secondaryActive = rdna4dcn::autoSecondaryIsActive();
    if (garnets3::dpms_may_unpin_uclk(fDpmsBlanked, secondaryActive)) {
        if (fUclkPinned) {
            (void)amdgpu::smu_set_soft_freq_range(*driver->deviceContext(), amdgpu::PPCLK::UCLK, 0u, 0u);
            fUclkPinned = false;
        }
    } else if (!fDpmsBlanked) {
        (void)pinUclkForModesetLocked(driver);
    }
    scheduleUclkWatchdogLocked();
}

void AMDGarnetPrimaryFramebuffer::scheduleUclkWatchdogLocked() {
    if (fUclkTimer && !fStopping && !fDpmsBlanked) {
        (void)fUclkTimer->setTimeoutMS(5000u);
    }
}

void AMDGarnetPrimaryFramebuffer::syncUclkWatchdog() {
    if (!fFbLock) return;
    IOLockLock(fFbLock);
    scheduleUclkWatchdogLocked();
    IOLockUnlock(fFbLock);
}

void AMDGarnetPrimaryFramebuffer::teardownUclkWatchdog() {
    IOTimerEventSource *uclkTimer = nullptr;
    IOWorkLoop *wl = nullptr;
    if (fFbLock) {
        IOLockLock(fFbLock);
        uclkTimer = fUclkTimer;
        fUclkTimer = nullptr;
        wl = fWorkLoop;
        if (wl) wl->retain();
        IOLockUnlock(fFbLock);
    } else {
        uclkTimer = fUclkTimer;
        fUclkTimer = nullptr;
        wl = fWorkLoop;
        if (wl) wl->retain();
    }
    if (uclkTimer) {
        uclkTimer->cancelTimeout();
        uclkTimer->disable();
        if (wl) wl->removeEventSource(uclkTimer);
        uclkTimer->release();
    }
    if (wl) {
        wl->release();
    }
}

void AMDGarnetPrimaryFramebuffer::uclkWatchdogTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = OSDynamicCast(AMDGarnetPrimaryFramebuffer, target);
    if (fb) fb->onUclkWatchdog();
}

void AMDGarnetPrimaryFramebuffer::onUclkWatchdog() {
    if (fStopping || !fFbLock) return;
    if (IOService *svc = garnet_driver_service_retained()) {
        GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
        IOLockLock(fFbLock);
        if (!fStopping && !fDpmsBlanked) {
            updateUclkPolicyLocked(drv);
        }
        IOLockUnlock(fFbLock);
        svc->release();
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::applyDpmsLocked(bool blank) {
    if (blank == fDpmsBlanked) return kIOReturnSuccess;

    uint32_t dpmsArg = 1u;
    const bool hwDpmsOn = rdna4dpms::boot_arg_enabled(
        PE_parse_boot_argn("garnet-dpms", &dpmsArg, sizeof(dpmsArg)), dpmsArg);

    IOService *svc = garnet_driver_service_retained();
    if (!svc) {
        fDpmsBlanked = blank;
        return kIOReturnSuccess;
    }
    GarnetDriver *drv = static_cast<GarnetDriver *>(svc);

    if (hwDpmsOn && rdna4dcn::bind(drv) == 0u) {
        if (!fActiveOutput.found) {
            rdna4aux::ActiveOutput live {};
            (void)detectLiveOutputLocked(drv, &live);
        }
        rdna4edidmodes::DetailedTiming curTiming {};
        const bool haveTiming = rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming);
        const uint32_t pclkKhz = haveTiming
                                     ? static_cast<uint32_t>((curTiming.pixelClockHz + 500ull) / 1000ull)
                                     : 0u;

        if (blank) {
            // Blank: tear down audio/VRR/HDR10, then blank DP/HDMI stream + DPCD D3 + disable PHY.
            teardownAudioAndVrrLocked(drv, "dpms-off");
            if (fActiveOutput.found) {
                rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                if (txn.ok) {
                    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-dpms-off" };
                    const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                    const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u,
                        rdna4modeset::kSeg2Otg0Control + fActiveOutput.otg * rdna4modeset::kSeg2OtgStride);
                    const rdna4dpms::OutputKind kind =
                        rdna4dpms::classify_output(fActiveOutput, otgCtrl, pclkKhz);

                    if (fHdrActive && fActiveOutput.isDp) {
                        (void)rdna4modeset::exitHdr10Signaling(hw, fActiveOutput, 0u);
                        fHdrActive = false;
                    }
                    if (kind == rdna4dpms::OutputKind::Dp) {
                        rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), true);
                        const rdna4dpms::OffResult off =
                            rdna4dpms::dpStreamOff(hw, fActiveOutput, &fDpmsSavedDp);
                        rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), false);
                        RDNA4LOG("primary-fb: DP DPMS OFF otg=%u blanked=%u d3=%u phyOff=%u",
                                 fActiveOutput.otg, off.streamBlanked ? 1u : 0u,
                                 off.sinkD3Written ? 1u : 0u, off.phyDisabled ? 1u : 0u);
                    } else if (kind == rdna4dpms::OutputKind::HdmiTmds) {
                        const rdna4dpms::OffResult off =
                            rdna4dpms::hdmiTmdsOff(hw, fActiveOutput, pclkKhz, &fDpmsSavedHdmi);
                        RDNA4LOG("primary-fb: HDMI TMDS DPMS OFF otg=%u blanked=%u phyOff=%u",
                                 fActiveOutput.otg, off.streamBlanked ? 1u : 0u, off.phyDisabled ? 1u : 0u);
                    } else if (kind == rdna4dpms::OutputKind::HdmiFrl) {
                        RDNA4LOG("primary-fb: HDMI FRL DPMS OFF refused fail-closed on otg=%u", fActiveOutput.otg);
                    }
                }
            }
        } else {
            // Wake: ensure GPU awake, pin UCLK, restore AUX pads + DPCD D0 + retrain/unblank link.
            (void)drv->ensureAwakeForDisplay();
            (void)pinUclkForModesetLocked(drv);

            bool needFullRetrain = false;
            if (fActiveOutput.found) {
                rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                if (txn.ok) {
                    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-dpms-wake" };
                    const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                    const rdna4ddcpad::DdcPadHw padHw = make_ddc_pad_hw(&cookie);
                    const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u,
                        rdna4modeset::kSeg2Otg0Control + fActiveOutput.otg * rdna4modeset::kSeg2OtgStride);
                    const rdna4dpms::OutputKind kind =
                        rdna4dpms::classify_output(fActiveOutput, otgCtrl, pclkKhz);

                    if (kind == rdna4dpms::OutputKind::Dp) {
                        rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), true);
                        const rdna4dpms::DpWakeResult wr =
                            rdna4dpms::dpStreamWake(hw, fActiveOutput, &padHw, fDpmsSavedDp);
                        rdna4dcn::ddc_aux_set_modeset_active(static_cast<uint8_t>(fAuxInst), false);
                        RDNA4LOG("primary-fb: DP DPMS WAKE otg=%u ok=%u d0=%u train=%u unblank=%u uflowFree=%u",
                                 fActiveOutput.otg, wr.ok ? 1u : 0u, wr.sinkD0Written ? 1u : 0u,
                                 wr.linkTrained ? 1u : 0u, wr.streamUnblanked ? 1u : 0u,
                                 wr.underflowFree ? 1u : 0u);
                        if (!wr.ok) needFullRetrain = true;
                    } else if (kind == rdna4dpms::OutputKind::HdmiTmds) {
                        const rdna4dpms::HdmiWakeResult wr =
                            rdna4dpms::hdmiTmdsWake(hw, fActiveOutput, fDpmsSavedHdmi);
                        RDNA4LOG("primary-fb: HDMI TMDS DPMS WAKE otg=%u ok=%u pclk=%u enc=%u phy=%u unblank=%u",
                                 fActiveOutput.otg, wr.ok ? 1u : 0u, wr.pixelClockSet ? 1u : 0u,
                                 wr.encoderSetup ? 1u : 0u, wr.phyEnabled ? 1u : 0u,
                                 wr.streamUnblanked ? 1u : 0u);
                    }
                }
            }
            if (needFullRetrain) {
                (void)applyHardwareModeLocked(fCurrentMode, fCurrentDepth, /*forceRetrain=*/true);
            } else if (haveTiming) {
                syncAudioAndVrrLocked(drv, curTiming);
            }
            bool hdrChg = false, hdrAct = false;
            syncHdr10SignalingLocked(&hdrChg, &hdrAct);
        }
    }

    fDpmsBlanked = blank;
    drv->notePrimaryDisplayActive(!blank);
    updateUclkPolicyLocked(drv);
    svc->release();

    RDNA4LOG("primary-fb: DPMS %s (otg=%u hw=%u)",
             blank ? "BLANK" : "UNBLANK", activeOtg(), hwDpmsOn ? 1u : 0u);
    return kIOReturnSuccess;
}

void AMDGarnetPrimaryFramebuffer::initForPM() {
    if (fPmRegistered) return;
    fPmRegistered = true;

    static IOPMPowerState powerStates[3] = {
        { 1, kIOPMPreventSystemSleep,                     0,            0,            0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMPreventSystemSleep,                     0,            kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable | kIOPMPreventSystemSleep, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    static IOPMPowerState s3PowerStates[3] = {
        { 1, 0,                 0,            0,            0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, 0,                 0,            kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };

    uint32_t s3Arg = 0u;
    bool allowS3 = garnet_s3::s3_boot_enabled(
        PE_parse_boot_argn("garnet-s3", &s3Arg, sizeof(s3Arg)), s3Arg);
    if (IOService *svc = garnet_driver_service_retained()) {
        auto *drv = static_cast<GarnetDriver *>(svc);
        allowS3 = drv->s3OptInEnabled();
        if (allowS3 && (!fPci || !drv->pci() || drv->pci() == fPci)) {
            fRegisteredPmChild = drv->registerFramebufferPowerChild(this);
        }
        svc->release();
    }

    registerPowerDriver(this, allowS3 ? s3PowerStates : powerStates, 3);
    acquireIdleSleepAssertionIfNeeded();
    temporaryPowerClampOn();
    // Hold at Doze (1) so AppleDisplay sleep/wake drives state 2 <-> 1 (DPMS) without
    // dropping to system-sleep state 0; garnet-dpms=0 clamps at state 2.
    changePowerStateTo(fDpmsAllowed ? 1ul : 2ul);
    if (IOService *p = getProvider()) {
        p->setProperty("IOPMIsPowerManaged", true);
    }
}

void AMDGarnetPrimaryFramebuffer::acquireIdleSleepAssertionIfNeeded() {
    uint32_t s3Arg = 0u;
    const bool s3OptIn = garnet_s3::s3_boot_enabled(
        PE_parse_boot_argn("garnet-s3", &s3Arg, sizeof(s3Arg)), s3Arg);
    (void)garnet_s3::acquire_idle_sleep_assertion(s3OptIn, fIdleSleepAssertion, [this]() -> uint64_t {
        IOPMrootDomain *rd = IOService::getPMRootDomain();
        if (!rd) return 0ull;
        return rd->createPMAssertion(kIOPMDriverAssertionPreventSystemIdleSleepBit,
                                     kIOPMDriverAssertionLevelOn,
                                     this, "GarnetPrimaryFramebuffer-F1A");
    });
}

void AMDGarnetPrimaryFramebuffer::releaseIdleSleepAssertion() {
    (void)garnet_s3::release_idle_sleep_assertion(fIdleSleepAssertion, [](uint64_t id) {
        if (IOPMrootDomain *rd = IOService::getPMRootDomain()) {
            (void)rd->releasePMAssertion(id);
        }
    });
}

void AMDGarnetPrimaryFramebuffer::disarmFams2ForSleep(GarnetDriver *driver) {
    if (!driver) return;
    DetCookie cookie { driver, resolve_dmu_seg2(driver) };
    const rdna4det::Hw hw = make_det_hw(&cookie);
    (void)rdna4fams2rt::kernel_disarm(
        fFams2, driver, getRegistryEntryID(), hw, rdna4fams2rt::DisarmReason::SleepOrShutdown, /*pinUclk=*/true);
}

void AMDGarnetPrimaryFramebuffer::disarmFams2ForFault() {
    if (IOService *svc = garnet_driver_service_retained()) {
        GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
        DetCookie cookie { drv, resolve_dmu_seg2(drv) };
        const rdna4det::Hw hw = make_det_hw(&cookie);
        (void)rdna4fams2rt::kernel_disarm(
            fFams2, drv, getRegistryEntryID(), hw, rdna4fams2rt::DisarmReason::Underflow, /*pinUclk=*/true);
        svc->release();
    }
}

void AMDGarnetPrimaryFramebuffer::drainSystemTransitions() {
    for (uint32_t i = 0u; i < 500u; ++i) {
        if (__atomic_load_n(&fTransitionCount, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(2);
    }
}

void AMDGarnetPrimaryFramebuffer::onSystemSleep(GarnetDriver *driver, bool enteringSleep) {
    if (!enteringSleep) return;
    garnet_primary_fb_block_system_transitions(true);
    drainSystemTransitions();
    disarmFams2ForSleep(driver);

    // Notify GarnetDisplayDdc and DisplayGammaController strictly OUTSIDE fFbLock!
    garnet_ddc_on_s3_suspend(0u);
    garnet::dcn::sharedDisplayGammaController().quiesceAllForS3();

    if (fFbLock) {
        IOLockLock(fFbLock);
        teardownAudioAndVrrLocked(driver, "s3-sleep");
        fHwVblArmed = false;
        fHwHpdArmed = false;
        IOLockUnlock(fFbLock);
    }
    if (driver) {
        const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
        (void)rdna4dcn::primaryVblIrqSet(driver, otg, false);
        for (uint32_t pin = 0u; pin < rdna4hpd::kMaxHpdPins; ++pin) {
            (void)rdna4dcn::primaryHpdIrqSet(driver, pin, false);
        }
    }
}

void AMDGarnetPrimaryFramebuffer::onSystemWake(GarnetDriver *driver) {
    garnet_primary_fb_resume_system_transitions();
    if (driver) {
        if (fFbLock) {
            IOLockLock(fFbLock);
            rdna4aux::ActiveOutput live {};
            (void)detectLiveOutputLocked(driver, &live);
            IOLockUnlock(fFbLock);
        }
        configureDetForActivePipe(driver);
        armHardwareVblIfReady(driver);
        armHardwareHpdIfReady(driver);
        reprogramCursorAfterModeset();
    }
    // Notify GarnetDisplayDdc and restore DCN 4.1 hardware gamma strictly OUTSIDE fFbLock!
    garnet_ddc_on_s3_resume(0u);
    if (driver && rdna4dcn::bind(driver) == 0u) {
        rdna4_display_txn gammaTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (gammaTxn.ok) {
            (void)garnet::dcn::sharedDisplayGammaController().restorePipeAfterResume(activeOtg());
        }
    }
    syncUclkWatchdog();
}

#endif /* !GARNET_BOOTKC_LATEBIND */
