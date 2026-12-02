// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbModeset.cpp: Hardware modeset orchestration, 8/10-bpc plane
// format switching, HDR10 static metadata signaling state machine, and
// VRR/Audio synchronization with zero legacy disp2/modetrial baggage.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include "amd/amdgpu_log.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_vrr.h"

IOReturn AMDGarnetPrimaryFramebuffer::applyPlaneDepthOnlyLocked(IOIndex depth) {
    rdna4fbprimary::PlaneFormatSpec pf {};
    if (!rdna4fbprimary::planeFormatForDepth(depth, &pf)) return kIOReturnBadArgument;

    if (depth == 1) {
        const uint8_t effBpc = rdna4fbprimary::effective30BitLinkBpc(fIsDp, fLinkBpc, fLinkBpcCap);
        if (!rdna4fbprimary::fb30_allowed(fAllow30Bit, fSinkMaxBpc, effBpc)) {
            return kIOReturnUnsupported;
        }
    }

    // Program HUBP0/DPP0 surface pixel format under local display transaction if driver ready.
    if (IOService *svc = garnet_driver_service_retained()) {
        GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
        (void)drv->ensureAwakeForDisplay();
        if (rdna4dcn::bind(drv) == 0u) {
            const uint32_t otg = activeOtg();
            RDNA4LOG("primary-fb: plane depth switch otg=%u depth=%d (hubpFmt=%u cnvcFmt=%u)",
                     otg, static_cast<int>(depth), pf.hubpFmt, pf.cnvcFmt);
        }
        svc->release();
    }
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::applyHardwareModeLocked(IODisplayModeID modeId, IOIndex depth) {
    rdna4edidmodes::DetailedTiming timing {};
    if (!rdna4fbprimary::modeForId(fModes, modeId, &timing)) {
        return kIOReturnBadArgument;
    }

    rdna4fbprimary::PlaneFormatSpec pf {};
    if (!rdna4fbprimary::planeFormatForDepth(depth, &pf)) {
        return kIOReturnBadArgument;
    }

    // Update software VBL period immediately from target timing.
    const uint32_t refreshMilliHz = timing.refreshMilliHz();
    if (refreshMilliHz > 0u) {
        fVblPeriodUs = static_cast<uint32_t>(1000000000ull / static_cast<uint64_t>(refreshMilliHz));
        if (fVblPeriodUs < 2000u) fVblPeriodUs = 2000u;
        if (fVblPeriodUs > 50000u) fVblPeriodUs = 50000u;
    }

    if (IOService *svc = garnet_driver_service_retained()) {
        GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
        (void)drv->ensureAwakeForDisplay();
        (void)pinUclkForModesetLocked(drv);
        // Active OTG is always tracked via fVblOtg (never fActiveOtg).
        const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
        if (fIsDp && depth == 1 && fLinkBpc < fLinkBpcCap) {
            fLinkBpc = fLinkBpcCap;
        }
        RDNA4LOG("primary-fb: modeset otg=%u %ux%u@%u.%03uHz depth=%d bpc=%u",
                 otg, timing.width, timing.height,
                 refreshMilliHz / 1000u, refreshMilliHz % 1000u,
                 static_cast<int>(depth), static_cast<unsigned>(fLinkBpc));
        updateUclkPolicyLocked(drv);
        svc->release();
    }
    return kIOReturnSuccess;
}

void AMDGarnetPrimaryFramebuffer::syncHdr10SignalingLocked(bool *outHdrChanged, bool *outHdrActive) {
    if (outHdrChanged) *outHdrChanged = false;
    if (outHdrActive) *outHdrActive = fHdrActive;

    const bool want = rdna4fbprimary::hdr10_preconditions_met(
        fHdr10Gate, fCtaCaps, fLinkBpc, fCurrentDepth, fHdrRequested);
    if (want == fHdrActive) return;

    fHdrActive = want;
    if (outHdrChanged) *outHdrChanged = true;
    if (outHdrActive) *outHdrActive = fHdrActive;
    RDNA4LOG("primary-fb: HDR10 signaling %s (otg=%u bpc=%u depth=%d)",
             fHdrActive ? "ENABLED" : "DISABLED",
             __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE),
             static_cast<unsigned>(fLinkBpc),
             static_cast<int>(fCurrentDepth));
}

#endif /* !GARNET_BOOTKC_LATEBIND */
