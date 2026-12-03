// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverPmS3.cpp: IOKit power management, S3 sleep/wake interest
// coordination, direct-PCI framebuffer PM ordering, DPMS UCLK unpin coordination,
// and opt-in Runtime PM (D3hot + BAMACO/BACO) delegating to garnet_s3_lifecycle.cpp.

#include "GarnetDriver.hpp"
#include "regs.hpp"

#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>

#include "GarnetPrimaryFramebuffer.hpp"
#include "amd/amdgpu_log.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_telemetry.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/native_s1c.h"
#include "dcn/dcn.hpp"

namespace {

static IOPMPowerState gGarnetPowerStatesS3Off[2] = {
    // State 0: Running (kIOPMPreventSystemSleep preserved when garnet-s3=0 default OFF)
    { kIOPMPowerStateVersion1, kIOPMPreventSystemSleep, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    // State 1: Full Power (Running, preventing system sleep while S3 opt-in is off)
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable | kIOPMPreventSystemSleep, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

static IOPMPowerState gGarnetPowerStatesS3On[2] = {
    // State 0: Off / Suspended (garnet-s3=1)
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    // State 1: Full Power (Running)
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

} // namespace

void GarnetDriver::initPowerManagement() {
    if (pmInited) return;
    uint32_t s3Arg = 0u, runpmArg = 0u;
    const bool s3Present    = PE_parse_boot_argn("garnet-s3", &s3Arg, sizeof(s3Arg));
    const bool runpmPresent = PE_parse_boot_argn("garnet-runpm", &runpmArg, sizeof(runpmArg));
    s3OptIn    = garnets3::s3_opt_in(s3Present, s3Arg);
    runpmOptIn = garnets3::runpm_opt_in(runpmPresent, runpmArg);

    s3Machine.configure(s3OptIn);
    (void)amdgpu::s3_snapshot_pci(pciDevice, bar0Size, &s3PciSnap);

    PMinit();
    if (pciDevice) pciDevice->joinPMtree(this);
    registerPowerDriver(this, s3OptIn ? gGarnetPowerStatesS3On : gGarnetPowerStatesS3Off, 2);
    changePowerStateTo(1ul);
    curPowerState = 1ul;
    pmInited = true;

    sleepNotifier = registerPrioritySleepWakeInterest(
        &GarnetDriver::s3SleepInterestTrampoline, this, nullptr);
    bringup.gfxOffSleepObserved = s3OptIn && (sleepNotifier != nullptr);

    // Arm optional Runtime PM controller (inert unless garnet-runpm=1).
    amdgpu::runpm_start(runPm, this, pciDevice, bringup, s3PciSnap,
                        bringup.reached, &GarnetDriver::coldPspReinitTrampoline, this, runpmOptIn);

    setProperty("Garnet,S3OptIn", s3OptIn);
    setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
    setProperty("Garnet,S3Status", s3OptIn ? "enabled" : "disabled");
}

bool GarnetDriver::registerFramebufferPowerChild(IOService *fb) {
    if (!fb || !pmInited || !s3OptIn) return false;
    return addPowerChild(fb) == kIOReturnSuccess;
}

void GarnetDriver::teardownPowerManagement() {
    amdgpu::runpm_stop(runPm);
    if (sleepNotifier) {
        sleepNotifier->remove();
        sleepNotifier = nullptr;
    }
    if (pmInited) {
        PMstop();
        pmInited = false;
    }
}

bool GarnetDriver::s3SuspendedOrQuarantined() const {
    return s3Machine.is_quarantined() ||
           s3Machine.state == garnet_s3::S3State::Suspending ||
           s3Machine.state == garnet_s3::S3State::Evicted ||
           s3Machine.state == garnet_s3::S3State::Suspended ||
           runPm.suspended || runPm.quarantined;
}

IOReturn GarnetDriver::ensureAwakeForDisplay() {
    if (s3Machine.is_quarantined() || runPm.quarantined) return kIOReturnAborted;
    return amdgpu::runpm_ensure_awake(runPm);
}

void GarnetDriver::notePrimaryDisplayActive(bool active) {
    primaryActive = active;
    const bool secondaryActive = rdna4dcn::autoSecondaryIsActive();
    const uint32_t activeCount = garnets3::gpu_active_display_count(primaryActive, secondaryActive);
    amdgpu::runpm_note_active_displays(runPm, activeCount);
}

IOReturn GarnetDriver::powerStateWillChangeTo(IOPMPowerFlags, unsigned long stateNumber, IOService *) {
    if (stateNumber == 0ul && !s3OptIn) {
        return kIOPMAckImplied;
    }
    return kIOPMAckImplied;
}

IOReturn GarnetDriver::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    if (!pmLock) return kIOPMAckImplied;
    IOLockLock(pmLock);
    const unsigned long prev = curPowerState;
    curPowerState = powerStateOrdinal;
    IOLockUnlock(pmLock);

    if (s3OptIn && prev != powerStateOrdinal) {
        if (powerStateOrdinal == 0ul) {
            (void)performS3Suspend();
        } else {
            (void)performS3Resume();
        }
    }
    return kIOPMAckImplied;
}

IOReturn GarnetDriver::s3SleepInterestTrampoline(void *target, void *, UInt32 messageType,
                                                 IOService *, void *, vm_size_t) {
    GarnetDriver *self = static_cast<GarnetDriver *>(target);
    return self ? self->handleSystemSleepMessage(messageType) : kIOReturnSuccess;
}

IOReturn GarnetDriver::handleSystemSleepMessage(UInt32 messageType) {
    if (messageType == kIOMessageSystemWillPowerOff ||
        messageType == kIOMessageSystemWillRestart) {
        (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::Shutdown);
        return kIOReturnSuccess;
    }
    if (!s3OptIn) return kIOReturnSuccess;

    if (messageType == kIOMessageCanSystemSleep) {
        if (s3Machine.is_quarantined()) return kIOReturnAborted;
        return kIOReturnSuccess;
    }
    if (messageType == kIOMessageSystemWillSleep) {
        amdgpu::runpm_set_s3_inhibit(runPm, true);
        (void)amdgpu::runpm_ensure_awake(runPm);
        garnet_primary_fb_block_system_transitions(true);
        garnet_primary_fb_drain_system_transitions();
        garnet_primary_fb_disarm_fams2_for_sleep(this);
        garnet_primary_fb_notify_sleep(this, true);
        rdna4dcn::autoSecondarySuspendForS3(this);
        rdna4dcn::dmubHandoffSuspend();
        (void)s3Machine.on_fb_power_off();
        const IOReturn rc = performS3Suspend();
        if (rc != kIOReturnSuccess) {
            // Unwind display, secondary, DMUB, transition block, and RunPM inhibit so a
            // refused suspend (e.g. low-RAM eviction OOM) never strands a black display.
            (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillNotSleep);
            (void)s3Machine.on_fb_power_on();
            rdna4dcn::handoffDalDmub(this);
            garnet_primary_fb_resume_system_transitions();
            garnet_primary_fb_notify_wake(this);
            rdna4dcn::autoSecondaryResumeFromS3(this);
            amdgpu::runpm_set_s3_inhibit(runPm, false);
        }
        return rc;
    }
    if (messageType == kIOMessageSystemWillNotSleep) {
        if (s3Machine.state != garnet_s3::S3State::Suspended) {
            (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillNotSleep);
        }
        if (s3Machine.state == garnet_s3::S3State::Suspending ||
            s3Machine.state == garnet_s3::S3State::Evicted) {
            amdgpu::n1c_s3_discard_evicted();
            amdgpu::n1c_timeline_s3_resume();
            (void)amdgpu::n1c_sdma_user_s3_resume(bringup);
            (void)amdgpu::n1c_iosurf_shadow_s3_resume(bringup);
            amdgpu::n1c_pm_abort_suspend(bringup);
            (void)s3Machine.abort_suspend_early();
            (void)s3Machine.on_fb_power_on();
            garnet_primary_fb_resume_system_transitions();
            garnet_primary_fb_notify_wake(this);
            rdna4dcn::autoSecondaryResumeFromS3(this);
        } else {
            garnet_primary_fb_resume_system_transitions();
        }
        amdgpu::runpm_set_s3_inhibit(runPm, false);
        return kIOReturnSuccess;
    }
    if (messageType == kIOMessageSystemWillPowerOn) {
        (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillPowerOn);
        return kIOReturnSuccess;
    }
    if (messageType == kIOMessageSystemHasPoweredOn) {
        (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::HasPoweredOn);
        const IOReturn rc = performS3Resume();
        garnet_primary_fb_resume_system_transitions();
        if (rc == kIOReturnSuccess) {
            garnet_primary_fb_notify_wake(this);
        }
        amdgpu::runpm_set_s3_inhibit(runPm, false);
        return rc;
    }
    return kIOReturnSuccess;
}

IOReturn GarnetDriver::performS3Suspend() {
    if (!pmLock) return kIOReturnNotReady;
    IOLockLock(pmLock);
    if (s3Machine.state == garnet_s3::S3State::Suspended) {
        IOLockUnlock(pmLock);
        return kIOReturnSuccess;
    }
    if (s3Machine.begin_suspend() != garnet_s3::TransitionError::Ok) {
        IOLockUnlock(pmLock);
        return kIOReturnNotReady;
    }

    quiesceThermalTelemetry();
    amdgpu::telemetry_v2_arm(false);

    const IOReturn brc = amdgpu::n1c_pm_begin_suspend(bringup, 3000u);
    if (brc != kIOReturnSuccess) {
        (void)s3Machine.refuse_suspend_oom();
        amdgpu::telemetry_v2_arm(true);
        IOLockUnlock(pmLock);
        return brc;
    }

    amdgpu::n1c_timeline_s3_quiesce();
    const IOReturn sqrc = amdgpu::n1c_sdma_user_s3_quiesce(bringup, 200000u);
    const IOReturn shrc = (sqrc == kIOReturnSuccess)
                              ? amdgpu::n1c_iosurf_shadow_s3_quiesce(bringup, 200000u)
                              : sqrc;
    if (shrc != kIOReturnSuccess) {
        amdgpu::n1c_timeline_s3_resume();
        (void)amdgpu::n1c_sdma_user_s3_resume(bringup);
        (void)amdgpu::n1c_iosurf_shadow_s3_resume(bringup);
        amdgpu::n1c_pm_abort_suspend(bringup);
        (void)s3Machine.refuse_suspend_oom();
        amdgpu::telemetry_v2_arm(true);
        IOLockUnlock(pmLock);
        return shrc;
    }

    uint64_t evBytes = 0ull;
    uint32_t evChunks = 0u;
    const IOReturn erc = amdgpu::n1c_s3_evict_vram(bringup, &evBytes, &evChunks);
    if (erc != kIOReturnSuccess) {
        amdgpu::n1c_timeline_s3_resume();
        (void)amdgpu::n1c_sdma_user_s3_resume(bringup);
        (void)amdgpu::n1c_iosurf_shadow_s3_resume(bringup);
        amdgpu::n1c_pm_abort_suspend(bringup);
        (void)s3Machine.refuse_suspend_oom();
        amdgpu::telemetry_v2_arm(true);
        IOLockUnlock(pmLock);
        return erc;
    }
    (void)s3Machine.mark_evicted();

    (void)amdgpu::s3_snapshot_pci(pciDevice, bar0Size, &s3PciSnap);
    if (irqSource) irqSource->disable();
    const kern_return_t hkr = amdgpu::bringup_hw_suspend(bringup, /*sendPrepareUnload=*/true);
    if (hkr != kIOReturnSuccess) {
        RDNA4LOG("s3: bringup_hw_suspend returned 0x%x", hkr);
    }
    (void)amdgpu::gfx_off_power_event(devCtx, bringup.smu, amdgpu::GfxOffPowerEvent::WillSleep);

    amdgpu::n1c_pm_finish_suspend();
    (void)s3Machine.finish_suspend();
    setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
    IOLockUnlock(pmLock);
    RDNA4LOG("s3: suspend complete (evicted %llu MiB in %u chunks)",
             (unsigned long long)(evBytes >> 20), evChunks);
    return kIOReturnSuccess;
}

IOReturn GarnetDriver::performS3Resume() {
    if (!pmLock) return kIOReturnNotReady;
    IOLockLock(pmLock);
    if (s3Machine.state != garnet_s3::S3State::Suspended) {
        IOLockUnlock(pmLock);
        return kIOReturnSuccess;
    }

    // Restore and verify PCI MSE/BME/BAR0..5/ReBAR BEFORE touching any BAR5 MMIO register.
    garnets3::WakeVerifyResult vres = garnets3::WakeVerifyResult::Ok;
    if (!amdgpu::s3_restore_and_verify_pci(pciDevice, s3PciSnap, &vres)) {
        s3Machine.quarantine(garnet_s3::QuarantineReason::RebarRestoreFailed);
        amdgpu::n1c_pm_quarantine();
        amdgpu::n1c_s3_discard_evicted();
        setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
        IOLockUnlock(pmLock);
        return kIOReturnIOError;
    }

    // Detect aborted S3 (live ticking PSP C2PMSG_81 across two reads 100 ms apart).
    const uint32_t s1 = mmioRead32(rdna4::regs::kMp0C2pMsg81);
    IOSleep(100);
    const uint32_t s2 = mmioRead32(rdna4::regs::kMp0C2pMsg81);
    const bool abortedS3 = garnets3::need_mode1_reset_on_resume(s1, s2);
    (void)s3Machine.begin_wake(abortedS3);
    (void)s3Machine.mark_rebar_checked();

    configurePatWcIfRequested();
    const bool pspOk = coldReinitAfterS3(abortedS3);
    const kern_return_t rkr = pspOk
        ? amdgpu::bringup_hw_resume(bringup, bringup.reached, /*skipPspStages=*/true)
        : kIOReturnIOError;
    if (rkr != kIOReturnSuccess) {
        devCtx.gfxoffPowerQuarantined = true;
        s3Machine.quarantine(garnet_s3::QuarantineReason::HwResumeFailed);
        amdgpu::n1c_pm_quarantine();
        amdgpu::n1c_s3_discard_evicted();
        setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
        IOLockUnlock(pmLock);
        return rkr;
    }

    uint64_t restoredBytes = 0ull;
    const IOReturn vrc = amdgpu::n1c_s3_restore_vram(bringup, &restoredBytes);
    if (vrc != kIOReturnSuccess) {
        devCtx.gfxoffPowerQuarantined = true;
        s3Machine.quarantine(garnet_s3::QuarantineReason::VramRestoreFailed);
        amdgpu::n1c_pm_quarantine();
        setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
        IOLockUnlock(pmLock);
        return vrc;
    }

    const IOReturn crc = amdgpu::n1c_s3_restore_contexts(bringup);
    if (crc != kIOReturnSuccess) {
        devCtx.gfxoffPowerQuarantined = true;
        s3Machine.quarantine(garnet_s3::QuarantineReason::HwResumeFailed);
        amdgpu::n1c_pm_quarantine();
        setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
        IOLockUnlock(pmLock);
        return crc;
    }

    if (irqSource) irqSource->enable();
    amdgpu::vcn5::resume(bringup);
    amdgpu::n1c_timeline_s3_resume();
    (void)amdgpu::n1c_sdma_user_s3_resume(bringup);
    (void)amdgpu::n1c_iosurf_shadow_s3_resume(bringup);
    (void)s3Machine.mark_restored();
    (void)s3Machine.finish_wake();
    (void)s3Machine.on_fb_power_on();
    amdgpu::n1c_pm_resume_open();
    __atomic_store_n(&telemReady, (telemThmBaseDw != 0u && mmioBase != nullptr) ? 1u : 0u, __ATOMIC_RELEASE);
    amdgpu::telemetry_v2_arm(true);
    amdgpu::runpm_refresh_pci_snapshot(runPm, s3PciSnap);
    publishGfxOffProperties();
    setProperty("Garnet,S3State", garnet_s3::s3_state_name(s3Machine.state));
    IOLockUnlock(pmLock);

    garnet_primary_fb_notify_wake(this);
    rdna4dcn::autoSecondaryResumeFromS3(this);
    RDNA4LOG("s3: resume complete (restored %llu MiB, aborted=%u)",
             (unsigned long long)(restoredBytes >> 20), abortedS3 ? 1u : 0u);
    return kIOReturnSuccess;
}
