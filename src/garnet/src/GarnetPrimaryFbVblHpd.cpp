// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbVblHpd.cpp: Hardware VBL interrupt dispatch + watchdog
// fallback timer + safe vblDispatchDrain, plus hardware HPD IRQ + debounce/
// recovery timer forwarding HPD state to GarnetDisplayDdc with ZERO fFbLock.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <pexpert/pexpert.h>

#include "amd/amdgpu_log.h"
#include "amd/native_disp.h"
#include "dcn/dcn.hpp"

using namespace garnet_primary_fb_internal;

uint32_t AMDGarnetPrimaryFramebuffer::vblInitialTimeoutUs() const {
    return rdna4vbl::initial_timer_us(fVblPeriodUs, fHwVblArmed);
}

void AMDGarnetPrimaryFramebuffer::setupVblAndHpdTimers() {
    if (!fFbLock) return;
    IOLockLock(fFbLock);
    const bool already = (fWorkLoop != nullptr) || fStopping;
    IOLockUnlock(fFbLock);
    if (already) return;

    IOWorkLoop *wl = IOWorkLoop::workLoop();
    if (!wl) return;

    IOTimerEventSource *vbl = IOTimerEventSource::timerEventSource(this, &AMDGarnetPrimaryFramebuffer::vblTimerTrampoline);
    if (vbl && wl->addEventSource(vbl) == kIOReturnSuccess) {
        vbl->enable();
    } else if (vbl) {
        vbl->release();
        vbl = nullptr;
    }

    IOTimerEventSource *hpd = IOTimerEventSource::timerEventSource(this, &AMDGarnetPrimaryFramebuffer::hpdTimerTrampoline);
    if (hpd && wl->addEventSource(hpd) == kIOReturnSuccess) {
        hpd->enable();
    } else if (hpd) {
        hpd->release();
        hpd = nullptr;
    }

    IOTimerEventSource *uclk = IOTimerEventSource::timerEventSource(this, &AMDGarnetPrimaryFramebuffer::uclkWatchdogTrampoline);
    if (uclk && wl->addEventSource(uclk) == kIOReturnSuccess) {
        uclk->enable();
    } else if (uclk) {
        uclk->release();
        uclk = nullptr;
    }

    bool install = false;
    IOLockLock(fFbLock);
    if (!fWorkLoop && !fStopping) {
        fWorkLoop  = wl;
        fVblTimer  = vbl;
        fHpdTimer  = hpd;
        fUclkTimer = uclk;
        install = true;
    }
    IOLockUnlock(fFbLock);

    if (!install) {
        if (vbl) { vbl->cancelTimeout(); vbl->disable(); wl->removeEventSource(vbl); vbl->release(); }
        if (hpd) { hpd->cancelTimeout(); hpd->disable(); wl->removeEventSource(hpd); hpd->release(); }
        if (uclk) { uclk->cancelTimeout(); uclk->disable(); wl->removeEventSource(uclk); uclk->release(); }
        wl->release();
    }
}

void AMDGarnetPrimaryFramebuffer::teardownVblAndHpdTimers() {
    IOTimerEventSource *vbl = nullptr;
    IOTimerEventSource *hpd = nullptr;
    IOWorkLoop *wl = nullptr;
    if (fFbLock) {
        IOLockLock(fFbLock);
        vbl = fVblTimer;
        fVblTimer = nullptr;
        hpd = fHpdTimer;
        fHpdTimer = nullptr;
        wl = fWorkLoop;
        fWorkLoop = nullptr;
        IOLockUnlock(fFbLock);
    } else {
        vbl = fVblTimer; fVblTimer = nullptr;
        hpd = fHpdTimer; fHpdTimer = nullptr;
        wl = fWorkLoop; fWorkLoop = nullptr;
    }
    if (vbl) {
        vbl->cancelTimeout();
        vbl->disable();
        if (wl) wl->removeEventSource(vbl);
        vbl->release();
    }
    if (hpd) {
        hpd->cancelTimeout();
        hpd->disable();
        if (wl) wl->removeEventSource(hpd);
        hpd->release();
    }
    if (wl) {
        wl->release();
    }
}

void AMDGarnetPrimaryFramebuffer::vblDispatchDrain() {
    for (uint32_t i = 0u; i < 500u; ++i) {
        if (__atomic_load_n(&fVblInFlight, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(1);
    }
}

void AMDGarnetPrimaryFramebuffer::connectDispatchDrain() {
    for (uint32_t i = 0u; i < 500u; ++i) {
        if (__atomic_load_n(&fConnectInFlight, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(1);
    }
}

void AMDGarnetPrimaryFramebuffer::armHardwareVblIfReady(GarnetDriver *driver) {
    if (!driver || fStopping || !fFbLock) return;
    uint32_t arg = 1u;
    const bool bootOn = rdna4vbl::boot_arg_enabled(
        PE_parse_boot_argn("garnet-vbl-irq", &arg, sizeof(arg)), arg);
    if (!bootOn) return;

    const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
    const bool armed = rdna4dcn::primaryVblIrqSet(driver, otg, true);
    IOLockLock(fFbLock);
    fHwVblArmed = armed;
    rdna4vbl::reset_storm(fVblStorm);
    IOLockUnlock(fFbLock);
}

void AMDGarnetPrimaryFramebuffer::armHardwareHpdIfReady(GarnetDriver *driver) {
    if (!driver || fStopping || !fFbLock) return;
    const bool armed = rdna4dcn::primaryHpdIrqSet(driver, fHpdPin, true);
    IOLockLock(fFbLock);
    fHwHpdArmed = armed;
    for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
        if (!fHpdStorm[p].tripped) {
            rdna4vbl::reset_storm(fHpdStorm[p]);
        }
    }
    IOLockUnlock(fFbLock);
}

void AMDGarnetPrimaryFramebuffer::vblTimerTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = OSDynamicCast(AMDGarnetPrimaryFramebuffer, target);
    if (fb) fb->onVblTimer();
}

void AMDGarnetPrimaryFramebuffer::hpdTimerTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = OSDynamicCast(AMDGarnetPrimaryFramebuffer, target);
    if (fb) fb->onHpdTimer();
}

void AMDGarnetPrimaryFramebuffer::onHardwareVbl(uint32_t otg) {
    if (fStopping || !fFbLock) return;
    if (otg != __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE)) return;

    const uint64_t nowNs = fb_now_ns();
    IOFBInterruptProc proc = nullptr;
    OSObject *target = nullptr;
    void *ref = nullptr;
    bool stormTripped = false;

    IOLockLock(fFbLock);
    if (rdna4vbl::record_irq(fVblStorm, nowNs)) {
        fHwVblArmed = false;
        stormTripped = true;
    } else {
        fLastHwVblNs = nowNs;
        if (fVblSlot.used && fVblSlot.enabled && fVblSlot.proc) {
            proc   = fVblSlot.proc;
            target = fVblSlot.target;
            ref    = fVblSlot.ref;
            __atomic_fetch_add(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
        }
    }
    IOLockUnlock(fFbLock);

    if (stormTripped) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            (void)rdna4dcn::primaryVblIrqSet(drv, otg, false);
            drv->release();
        }
        RDNA4LOG("primary-fb: VBL IRQ storm guard tripped on otg=%u (falling back to timer)", otg);
        return;
    }

    if (proc) {
        proc(target, ref);
        __atomic_fetch_sub(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
    }
    // Observe VBL timestamp strictly outside fFbLock, only when scanout IRQ
    // did not already observe this VBL (prevents double-counting vblObservations).
    if (!rdna4dcn::scanActive()) {
        rdna4dcn::vrrPacingObserveVbl(otg, nowNs);
    }
}

void AMDGarnetPrimaryFramebuffer::onVblTimer() {
    if (fStopping || !fFbLock) return;
    const uint64_t nowNs = fb_now_ns();

    IOFBInterruptProc proc = nullptr;
    OSObject *target = nullptr;
    void *ref = nullptr;
    uint32_t nextUs = fVblPeriodUs;
    IOTimerEventSource *vblTimer = nullptr;

    IOLockLock(fFbLock);
    const bool suppressed = rdna4vbl::should_suppress_timer(fHwVblArmed, nowNs, fLastHwVblNs, fVblPeriodUs);
    nextUs = rdna4vbl::rearm_timer_us(fVblPeriodUs, fHwVblArmed, suppressed);
    if (!suppressed && fVblSlot.used && fVblSlot.enabled && fVblSlot.proc) {
        proc   = fVblSlot.proc;
        target = fVblSlot.target;
        ref    = fVblSlot.ref;
        __atomic_fetch_add(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
    }
    const bool rearm = !fStopping && fVblSlot.used && fVblSlot.enabled;
    if (rearm && fVblTimer) {
        vblTimer = fVblTimer;
        vblTimer->retain();
    }
    IOLockUnlock(fFbLock);

    if (proc) {
        proc(target, ref);
        __atomic_fetch_sub(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
    }
    if (vblTimer) {
        (void)vblTimer->setTimeoutUS(nextUs);
        vblTimer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::onHardwareHpd(uint32_t hpd, bool isShortPulse, bool senseHigh) {
    if (fStopping || !fFbLock || hpd >= rdna4hpd::kMaxHpdPins) return;
    const uint64_t nowNs = fb_now_ns();

    bool stormTripped = false;
    bool isPrimary = false;
    IOTimerEventSource *hpdTimer = nullptr;

    IOLockLock(fFbLock);
    if (rdna4vbl::record_irq(fHpdStorm[hpd], nowNs)) {
        if (hpd == fHpdPin) {
            fHwHpdArmed = false;
        }
        stormTripped = true;
    } else {
        // On headless boot (no active display yet), adopt the first hotplugged port as primary.
        if (!fDisplayConnected && !fActiveOutput.found && senseHigh && hpd < rdna4hpd::kMaxHpdPins) {
            fHpdPin = hpd;
        }
        if (hpd == fHpdPin) {
            isPrimary = true;
            fHpdPendingSense = senseHigh ? 1u : 0u;
            fHpdPendingShort = isShortPulse;
            if (!fStopping && fHpdTimer) {
                hpdTimer = fHpdTimer;
                hpdTimer->retain();
            }
        }
    }
    IOLockUnlock(fFbLock);

    if (stormTripped) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            (void)rdna4dcn::primaryHpdIrqSet(drv, hpd, false);
            drv->release();
        }
        RDNA4LOG("primary-fb: HPD IRQ storm guard tripped on hpd=%u (masking pin)", hpd);
        return;
    }

    if (!isPrimary) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            rdna4dcn::autoSecondaryOnHpd(drv, hpd, senseHigh);
            drv->release();
        }
        return;
    }

    if (hpdTimer) {
        (void)hpdTimer->setTimeoutMS(isShortPulse ? 20u : rdna4hpd::kDefaultDebounceMs);
        hpdTimer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::onHpdTimer() {
    if (fStopping || !fFbLock) return;

    bool connected = true;
    bool hdrChanged = false;
    bool hdrActive = false;
    bool didRecover = false;
    GarnetDdcHeadConfig ddcCfg {};
    IOFBInterruptProc proc = nullptr;
    OSObject *target = nullptr;
    void *ref = nullptr;

    IOLockLock(fFbLock);
    connected = (fHpdPendingSense != 0u);
    const bool isShort = fHpdPendingShort;
    fDisplayConnected = connected;

    if (GarnetDriver *drv = retainOwnerDriver()) {
        if (!connected) {
            teardownAudioAndVrrLocked(drv, "hpd-unplug");
        } else {
            if (isShort && fActiveOutput.found && fActiveOutput.isDp && fActiveOutput.auxValid &&
                rdna4dcn::bind(drv) == 0u) {
                // DP short HPD pulse (IRQ_HPD): inspect DPCD 0x0202..0x0204 lane lock & align.
                bool linkHealthy = true;
                {
                    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                    if (txn.ok) {
                        PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-hpd-short" };
                        const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                        uint8_t st[3] {};
                        if (rdna4aux::dpcdRead(hw.auxIo, fActiveOutput.aux, fActiveOutput.hpd, 0x0202u, st, 3u)) {
                            const uint8_t lanes = (fTrainedLanes >= 1u && fTrainedLanes <= 4u) ? fTrainedLanes : 4u;
                            linkHealthy = (st[2] & 0x01u) != 0u;
                            for (uint8_t l = 0u; l < lanes; ++l) {
                                const uint8_t nib = (st[l / 2u] >> ((l & 1u) * 4u)) & 0x0fu;
                                if ((nib & 0x07u) != 0x07u) linkHealthy = false;
                            }
                        } else {
                            linkHealthy = false;
                        }
                    }
                }
                if (!linkHealthy && !fDpmsBlanked) {
                    RDNA4LOG("primary-fb: DP short-HPD detected link drop on otg=%u — retraining", activeOtg());
                    if (applyHardwareModeLocked(fCurrentMode, fCurrentDepth, /*forceRetrain=*/true) == kIOReturnSuccess) {
                        syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
                        didRecover = true;
                    }
                }
            } else {
                // Long HPD reconnect: refresh live EDID/output, rebuild mode table, retrain & restore active mode.
                if (refreshLiveEdidLocked(drv)) {
                    decodeEdidCapsLocked();
                    rebuildModeTableLocked();
                }
                if (!fDpmsBlanked) {
                    IODisplayModeID targetMode = fCurrentMode;
                    rdna4edidmodes::DetailedTiming t {};
                    if (!rdna4fbprimary::modeForId(fModes, targetMode, &t)) {
                        targetMode = static_cast<IODisplayModeID>(fModes.activeModeId);
                    }
                    if (applyHardwareModeLocked(targetMode, fCurrentDepth, /*forceRetrain=*/true) == kIOReturnSuccess) {
                        fCurrentMode = targetMode;
                        syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
                        didRecover = true;
                    }
                }
            }
        }
        drv->release();
    }

    ddcCfg = buildDdcHeadConfigLocked();
    if (fConnectSlot.used && fConnectSlot.enabled && fConnectSlot.proc) {
        proc   = fConnectSlot.proc;
        target = fConnectSlot.target;
        ref    = fConnectSlot.ref;
        __atomic_fetch_add(&fConnectInFlight, 1u, __ATOMIC_ACQ_REL);
    }
    IOLockUnlock(fFbLock);

    // Notify GarnetDisplayDdc strictly OUTSIDE fFbLock!
    garnet_ddc_on_hpd(0u, connected, &ddcCfg);
    if (hdrChanged) {
        garnet_ddc_set_hdr_active(0u, hdrActive);
    }
    if (didRecover) {
        rdna4disp_on_mode_change();
        if (GarnetDriver *drv = retainOwnerDriver()) {
            armHardwareVblIfReady(drv);
            drv->release();
        }
        reprogramCursorAfterModeset();
    }

    if (proc) {
        proc(target, ref);
        __atomic_fetch_sub(&fConnectInFlight, 1u, __ATOMIC_ACQ_REL);
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::registerForInterruptType(IOSelect interruptType,
                                                               IOFBInterruptProc proc,
                                                               OSObject *target,
                                                               void *ref,
                                                               void **interruptRef) {
    if (!proc || !interruptRef || !fFbLock) return kIOReturnBadArgument;
    *interruptRef = nullptr;

    IOTimerEventSource *vblTimer = nullptr;
    IOLockLock(fFbLock);
    IrqSlot *slot = nullptr;
    if (interruptType == kIOFBVBLInterruptType) {
        slot = &fVblSlot;
    } else if (interruptType == kIOFBConnectInterruptType) {
        slot = &fConnectSlot;
    } else {
        IOLockUnlock(fFbLock);
        return kIOReturnUnsupported;
    }

    slot->used    = true;
    slot->enabled = true;
    slot->type    = interruptType;
    slot->proc    = proc;
    slot->target  = target;
    slot->ref     = ref;
    *interruptRef = slot;
    const uint32_t initUs = vblInitialTimeoutUs();
    if (interruptType == kIOFBVBLInterruptType && !fStopping && fVblTimer) {
        vblTimer = fVblTimer;
        vblTimer->retain();
    }
    IOLockUnlock(fFbLock);

    if (vblTimer) {
        (void)vblTimer->setTimeoutUS(initUs);
        vblTimer->release();
    }
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::unregisterInterrupt(void *interruptRef) {
    if (!interruptRef || !fFbLock) return kIOReturnBadArgument;

    bool wasVbl = false;
    bool wasConnect = false;
    IOTimerEventSource *vblTimer = nullptr;
    IOLockLock(fFbLock);
    if (interruptRef == &fVblSlot) {
        fVblSlot = IrqSlot{};
        wasVbl = true;
        if (fVblTimer) {
            vblTimer = fVblTimer;
            vblTimer->retain();
        }
    } else if (interruptRef == &fConnectSlot) {
        fConnectSlot = IrqSlot{};
        wasConnect = true;
    } else {
        IOLockUnlock(fFbLock);
        return kIOReturnBadArgument;
    }
    IOLockUnlock(fFbLock);

    if (wasVbl) {
        if (vblTimer) {
            vblTimer->cancelTimeout();
            vblTimer->release();
        }
        vblDispatchDrain();
    }
    if (wasConnect) {
        connectDispatchDrain();
    }
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setInterruptState(void *interruptRef, UInt32 state) {
    if (!interruptRef || !fFbLock) return kIOReturnBadArgument;

    bool armVbl = false;
    uint32_t initUs = fVblPeriodUs;
    IOTimerEventSource *vblTimer = nullptr;
    IOLockLock(fFbLock);
    if (interruptRef == &fVblSlot && fVblSlot.used) {
        fVblSlot.enabled = (state != 0u);
        armVbl = fVblSlot.enabled && !fStopping;
        initUs = vblInitialTimeoutUs();
        if (fVblTimer) {
            vblTimer = fVblTimer;
            vblTimer->retain();
        }
    } else if (interruptRef == &fConnectSlot && fConnectSlot.used) {
        fConnectSlot.enabled = (state != 0u);
    } else {
        IOLockUnlock(fFbLock);
        return kIOReturnBadArgument;
    }
    IOLockUnlock(fFbLock);

    if (vblTimer) {
        if (armVbl) (void)vblTimer->setTimeoutUS(initUs);
        else vblTimer->cancelTimeout();
        vblTimer->release();
    }
    return kIOReturnSuccess;
}

#endif /* !GARNET_BOOTKC_LATEBIND */
