// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbFams2Pm.cpp: Multi-pipe DET expansion (parameterized by
// fVblOtg), FAMS2/SubVP disarm on sleep/fault, UCLK pinning + watchdog timer,
// DPMS blank/unblank, F1A idle-sleep assertion, and S3 sleep/wake hooks with
// zero-fbLock GarnetDisplayDdc suspend/resume calls.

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

void AMDGarnetPrimaryFramebuffer::configureDetForActivePipe(GarnetDriver *driver) {
    if (!driver || !driver->deviceContext() || !driver->deviceContext()->rmmio) return;
    const uint32_t dmuSeg2 = resolve_dmu_seg2(driver);
    const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);

    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!txn.ok) return;

    DetCookie cookie { driver, dmuSeg2 };
    const rdna4det::Hw hw = make_det_hw(&cookie);
    (void)rdna4det::expand_single_pipe_det(hw, otg, 6u);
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
    if (fUclkTimer) {
        fUclkTimer->cancelTimeout();
        fUclkTimer->disable();
        if (fWorkLoop) fWorkLoop->removeEventSource(fUclkTimer);
        fUclkTimer->release();
        fUclkTimer = nullptr;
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
    fDpmsBlanked = blank;
    if (IOService *svc = garnet_driver_service_retained()) {
        GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
        drv->notePrimaryDisplayActive(!blank);
        updateUclkPolicyLocked(drv);
        svc->release();
    }
    RDNA4LOG("primary-fb: DPMS %s (otg=%u)",
             blank ? "BLANK" : "UNBLANK", __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE));
    return kIOReturnSuccess;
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

    // Notify GarnetDisplayDdc strictly OUTSIDE fFbLock!
    garnet_ddc_on_s3_suspend(0u);

    if (fFbLock) {
        IOLockLock(fFbLock);
        fHwVblArmed = false;
        fHwHpdArmed = false;
        IOLockUnlock(fFbLock);
    }
    if (driver) {
        const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
        (void)rdna4dcn::primaryVblIrqSet(driver, otg, false);
        (void)rdna4dcn::primaryHpdIrqSet(driver, fHpdPin, false);
    }
}

void AMDGarnetPrimaryFramebuffer::onSystemWake(GarnetDriver *driver) {
    garnet_primary_fb_resume_system_transitions();
    if (driver) {
        configureDetForActivePipe(driver);
        armHardwareVblIfReady(driver);
        armHardwareHpdIfReady(driver);
        reprogramCursorAfterModeset();
    }
    // Notify GarnetDisplayDdc strictly OUTSIDE fFbLock!
    garnet_ddc_on_s3_resume(0u);
    syncUclkWatchdog();
}

#endif /* !GARNET_BOOTKC_LATEBIND */
