// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_hdr_refwhite.cpp: Kernel coordinator for per-display HDR10 SDR reference
// white (boot-args, live UserClient updates, locked-HDR brightness slider
// bridging, and IORegistry telemetry).

#include "dcn_hdr_refwhite.hpp"

#include <IOKit/IOLocks.h>
#include <libkern/c++/OSBoolean.h>
#include <pexpert/pexpert.h>

#include "../GarnetDisplayNub.hpp"
#include "../GarnetDriver.hpp"
#include "../GarnetDriverInternal.hpp"
#include "../GarnetPrimaryFramebuffer.hpp"
#include "../amd/rdna4_log.h"
#include "GarnetDisplayDdc.hpp"
#include "dcn41_hdmi_auto.h"
#include "dcn_hdr_refwhite_pure.h"

namespace rdna4dcn {
namespace {

IOLock *gLock = nullptr;
volatile uint32_t gBootParsed = 0u;
rdna4hdr::PolicyTable gPolicy {};

volatile uint32_t gBootArgNitsAtomic = 0u;
volatile uint32_t gSliderModeAtomic = RDNA4_HDR_SLIDER_MODE_AUTO;
volatile uint32_t gEffNitsAtomic[rdna4hdr::kMaxHeads] = {
    DCN41_HDR_REFWHITE_DEFAULT_NITS,
    DCN41_HDR_REFWHITE_DEFAULT_NITS,
    DCN41_HDR_REFWHITE_DEFAULT_NITS,
    DCN41_HDR_REFWHITE_DEFAULT_NITS,
};
volatile uint32_t gPeakNitsAtomic[rdna4hdr::kMaxHeads] = {
    DCN41_HDR_PEAK_DEFAULT_NITS,
    DCN41_HDR_PEAK_DEFAULT_NITS,
    DCN41_HDR_PEAK_DEFAULT_NITS,
    DCN41_HDR_PEAK_DEFAULT_NITS,
};
volatile uint32_t gSliderMaxNitsAtomic[rdna4hdr::kMaxHeads] = {
    DCN41_HDR_SLIDER_MAX_DEFAULT_NITS,
    DCN41_HDR_SLIDER_MAX_DEFAULT_NITS,
    DCN41_HDR_SLIDER_MAX_DEFAULT_NITS,
    DCN41_HDR_SLIDER_MAX_DEFAULT_NITS,
};

IOLock *ensure_lock() {
    IOLock *lk = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&gLock, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

void sync_atomics_locked() {
    __atomic_store_n(&gBootArgNitsAtomic, gPolicy.bootArgNits, __ATOMIC_RELEASE);
    __atomic_store_n(&gSliderModeAtomic, gPolicy.sliderMode, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < rdna4hdr::kMaxHeads; ++i) {
        __atomic_store_n(&gEffNitsAtomic[i], gPolicy.effective_nits(i), __ATOMIC_RELEASE);
        __atomic_store_n(&gPeakNitsAtomic[i], gPolicy.peak_nits(i), __ATOMIC_RELEASE);
        __atomic_store_n(&gSliderMaxNitsAtomic[i], gPolicy.slider_max_nits(i), __ATOMIC_RELEASE);
    }
}

GarnetDriver *retain_ready_driver() {
    IOService *pci = garnet_driver_pci();
    if (!pci) return nullptr;
    IOService *svc = garnet_driver_for_pci_reg_id_retained(pci->getRegistryEntryID());
    GarnetDriver *drv = OSDynamicCast(GarnetDriver, svc);
    if (svc && !drv) {
        svc->release();
        return nullptr;
    }
    return drv;
}

}  // namespace

void hdrRefWhiteInitBootArgs() {
    if (__atomic_load_n(&gBootParsed, __ATOMIC_ACQUIRE) != 0u) return;
    IOLock *lk = ensure_lock();
    if (!lk) return;

    uint32_t rawRw = 0u;
    uint32_t rawSl = 1u;
    const bool hasRw = PE_parse_boot_argn("garnet-hdr-refwhite", &rawRw, sizeof(rawRw));
    const bool hasSl = PE_parse_boot_argn("garnet-hdr-slider", &rawSl, sizeof(rawSl));
    const uint32_t bootNits = rdna4hdr::boot_arg_refwhite_nits(hasRw, rawRw);
    const uint32_t sliderMode = rdna4hdr::boot_arg_hdr_slider_mode(hasSl, rawSl);

    bool firstInit = false;
    uint32_t eff0 = DCN41_HDR_REFWHITE_DEFAULT_NITS;
    IOLockLock(lk);
    if (__atomic_load_n(&gBootParsed, __ATOMIC_ACQUIRE) == 0u) {
        gPolicy.configure_boot(bootNits, sliderMode);
        sync_atomics_locked();
        eff0 = gPolicy.effective_nits(0u);
        __atomic_store_n(&gBootParsed, 1u, __ATOMIC_RELEASE);
        firstInit = true;
    }
    IOLockUnlock(lk);

    if (firstInit) {
        RDNA4LOG("hdr-refwhite: init bootArg=%u eff=%u nits sliderMode=%u",
                 bootNits, eff0, sliderMode);
    }
}

uint32_t hdrRefWhiteEffectiveNits(uint32_t dispIdx) {
    if (dispIdx >= rdna4hdr::kMaxHeads) {
        const uint32_t b = __atomic_load_n(&gBootArgNitsAtomic, __ATOMIC_ACQUIRE);
        return (b != 0u) ? b : DCN41_HDR_REFWHITE_DEFAULT_NITS;
    }
    return __atomic_load_n(&gEffNitsAtomic[dispIdx], __ATOMIC_ACQUIRE);
}

uint32_t hdrRefWhitePeakNits(uint32_t dispIdx) {
    if (dispIdx >= rdna4hdr::kMaxHeads) {
        return DCN41_HDR_PEAK_DEFAULT_NITS;
    }
    return __atomic_load_n(&gPeakNitsAtomic[dispIdx], __ATOMIC_ACQUIRE);
}

uint32_t hdrRefWhiteSliderMaxNits(uint32_t dispIdx) {
    if (dispIdx >= rdna4hdr::kMaxHeads) {
        return DCN41_HDR_SLIDER_MAX_DEFAULT_NITS;
    }
    return __atomic_load_n(&gSliderMaxNitsAtomic[dispIdx], __ATOMIC_ACQUIRE);
}

uint32_t hdrRefWhiteBootArgNits() {
    return __atomic_load_n(&gBootArgNitsAtomic, __ATOMIC_ACQUIRE);
}

uint32_t hdrRefWhiteSliderMode() {
    return __atomic_load_n(&gSliderModeAtomic, __ATOMIC_ACQUIRE);
}

bool hdrRefWhiteSliderAllowed() {
    return hdrRefWhiteSliderMode() != RDNA4_HDR_SLIDER_MODE_OFF;
}

void hdrRefWhiteNoteHeadState(uint32_t dispIdx,
                              bool online,
                              bool hdrActive,
                              uint32_t metaMaxLumNits,
                              uint8_t ctaMaxLumCode) {
    if (dispIdx >= rdna4hdr::kMaxHeads) return;
    IOLock *lk = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        hdrRefWhiteInitBootArgs();
        lk = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
        if (!lk) return;
    }
    IOLockLock(lk);
    gPolicy.note_head_state(dispIdx, online, hdrActive, metaMaxLumNits, ctaMaxLumCode);
    __atomic_store_n(&gEffNitsAtomic[dispIdx], gPolicy.effective_nits(dispIdx), __ATOMIC_RELEASE);
    __atomic_store_n(&gPeakNitsAtomic[dispIdx], gPolicy.peak_nits(dispIdx), __ATOMIC_RELEASE);
    __atomic_store_n(&gSliderMaxNitsAtomic[dispIdx], gPolicy.slider_max_nits(dispIdx), __ATOMIC_RELEASE);
    IOLockUnlock(lk);
}

void hdrRefWhiteNoteSliderLocked(uint32_t dispIdx, bool locked) {
    if (dispIdx >= rdna4hdr::kMaxHeads) return;
    IOLock *lk = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    gPolicy.note_slider_locked(dispIdx, locked);
    IOLockUnlock(lk);
}

IOReturn hdrRefWhiteGetUcState(RDNA4HdrRefWhiteState *out) {
    if (!out) return kIOReturnBadArgument;
    hdrRefWhiteInitBootArgs();
    IOLock *lk = ensure_lock();
    if (!lk) return kIOReturnNoMemory;
    IOLockLock(lk);
    gPolicy.fill_uc_state(out);
    IOLockUnlock(lk);
    return kIOReturnSuccess;
}

IOReturn hdrRefWhiteSetUcRequest(GarnetDriver *driver,
                                 const RDNA4HdrRefWhiteRequest &req,
                                 RDNA4HdrRefWhiteState *outState) {
    hdrRefWhiteInitBootArgs();
    if (!rdna4hdr::validate_uc_request(req)) {
        return kIOReturnBadArgument;
    }
    IOLock *lk = ensure_lock();
    if (!lk) return kIOReturnNoMemory;

    uint32_t eff[rdna4hdr::kMaxHeads] {};
    uint32_t peak[rdna4hdr::kMaxHeads] {};
    uint32_t sliderMax[rdna4hdr::kMaxHeads] {};
    const uint32_t start = (req.display_index == RDNA4_HDR_REFWHITE_DISP_ALL) ? 0u : req.display_index;
    const uint32_t end = (req.display_index == RDNA4_HDR_REFWHITE_DISP_ALL)
                             ? rdna4hdr::kMaxHeads
                             : (req.display_index + 1u);

    IOLockLock(lk);
    const bool ok = gPolicy.apply_live_set(req.display_index, req.ref_white_nits, RDNA4_HDR_REFWHITE_SRC_LIVE);
    if (ok) {
        sync_atomics_locked();
        for (uint32_t i = start; i < end; ++i) {
            eff[i] = gPolicy.effective_nits(i);
            peak[i] = gPolicy.peak_nits(i);
            sliderMax[i] = gPolicy.slider_max_nits(i);
        }
        if (outState) {
            gPolicy.fill_uc_state(outState);
        }
    }
    IOLockUnlock(lk);

    if (!ok) return kIOReturnBadArgument;

    for (uint32_t i = start; i < end; ++i) {
        if (i == 0u) {
            garnet_primary_fb_apply_hdr_refwhite(eff[0], peak[0]);
        } else {
            (void)autoSecondaryApplyHdrRefWhite(driver, i, eff[i], peak[i]);
            GarnetDisplayNub::publishHdrRefWhite(i, eff[i]);
        }
        garnet_ddc_sync_hdr_refwhite(i, eff[i], sliderMax[i]);
    }

    hdrRefWhitePublishDriverSummary(driver);
    RDNA4LOG("hdr-refwhite: live set disp=%u req=%u -> eff=%u nits",
             req.display_index, req.ref_white_nits, eff[start]);
    return kIOReturnSuccess;
}

void hdrRefWhiteApplyFromSlider(uint32_t dispIdx, uint32_t targetNits) {
    if (dispIdx >= rdna4hdr::kMaxHeads) return;
    hdrRefWhiteInitBootArgs();
    IOLock *lk = ensure_lock();
    if (!lk) return;

    const uint32_t clamped = dcn41_hdr_refwhite_clamp(targetNits);
    bool apply = false;
    uint32_t eff = DCN41_HDR_REFWHITE_DEFAULT_NITS;
    uint32_t peak = DCN41_HDR_PEAK_DEFAULT_NITS;

    IOLockLock(lk);
    if (gPolicy.slider_allowed() &&
        gPolicy.apply_live_set(dispIdx, clamped, RDNA4_HDR_REFWHITE_SRC_SLIDER)) {
        sync_atomics_locked();
        eff = gPolicy.effective_nits(dispIdx);
        peak = gPolicy.peak_nits(dispIdx);
        apply = true;
    }
    IOLockUnlock(lk);

    if (!apply) return;

    GarnetDriver *drv = retain_ready_driver();
    if (dispIdx == 0u) {
        garnet_primary_fb_apply_hdr_refwhite(eff, peak);
    } else {
        if (drv) {
            (void)autoSecondaryApplyHdrRefWhite(drv, dispIdx, eff, peak);
        }
        GarnetDisplayNub::publishHdrRefWhite(dispIdx, eff);
    }
    if (drv) {
        hdrRefWhitePublishDriverSummary(drv);
        drv->release();
    }
}

void hdrRefWhitePublishDriverSummary(GarnetDriver *driver) {
    if (!driver) return;
    const uint32_t bootNits = __atomic_load_n(&gBootArgNitsAtomic, __ATOMIC_ACQUIRE);
    const uint32_t eff0 = __atomic_load_n(&gEffNitsAtomic[0], __ATOMIC_ACQUIRE);
    const uint32_t sliderMode = __atomic_load_n(&gSliderModeAtomic, __ATOMIC_ACQUIRE);
    driver->setProperty("Garnet,HdrRefWhiteBootArgNits", static_cast<uint64_t>(bootNits), 32u);
    driver->setProperty("Garnet,HdrRefWhiteNits", static_cast<uint64_t>(eff0), 32u);
    driver->setProperty("Garnet,HdrSliderEnabled",
                        (sliderMode != RDNA4_HDR_SLIDER_MODE_OFF) ? kOSBooleanTrue : kOSBooleanFalse);
    driver->setProperty("Garnet,HdrSliderMode", static_cast<uint64_t>(sliderMode), 32u);
}

}  // namespace rdna4dcn
