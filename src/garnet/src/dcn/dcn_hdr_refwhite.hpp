// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_hdr_refwhite.hpp: Kernel coordinator for per-display HDR10 SDR reference
// white (boot-args, live UserClient updates, locked-HDR brightness slider
// bridging, and IORegistry telemetry).

#pragma once

#include <IOKit/IOReturn.h>
#include <stdint.h>

#include "../GarnetUserClientABI.h"

class GarnetDriver;

namespace rdna4dcn {

// Idempotent boot-arg parser (garnet-hdr-refwhite, garnet-hdr-slider).
void hdrRefWhiteInitBootArgs();

// Lock-free atomic readers safe under framebuffer/auto locks and display leases.
uint32_t hdrRefWhiteEffectiveNits(uint32_t dispIdx);
uint32_t hdrRefWhitePeakNits(uint32_t dispIdx);
uint32_t hdrRefWhiteSliderMaxNits(uint32_t dispIdx);
uint32_t hdrRefWhiteBootArgNits();
uint32_t hdrRefWhiteSliderMode();
bool     hdrRefWhiteSliderAllowed();

// Record display online/HDR10/peak-luminance metadata (zero HW/lease work).
void hdrRefWhiteNoteHeadState(uint32_t dispIdx,
                              bool online,
                              bool hdrActive,
                              uint32_t metaMaxLumNits,
                              uint8_t ctaMaxLumCode);

// Record whether DDC brightness is locked in HDR10 on dispIdx (zero HW/lease work).
void hdrRefWhiteNoteSliderLocked(uint32_t dispIdx, bool locked);

// UserClient handlers (called outside driver/FB/DDC locks).
IOReturn hdrRefWhiteGetUcState(RDNA4HdrRefWhiteState *out);
IOReturn hdrRefWhiteSetUcRequest(GarnetDriver *driver,
                                 const RDNA4HdrRefWhiteRequest &req,
                                 RDNA4HdrRefWhiteState *outState);

// Live callback from GarnetDisplayDdc when hdr10Active && hdrBrightnessLocked
// (called strictly outside h.lock and h.ioLock).
void hdrRefWhiteApplyFromSlider(uint32_t dispIdx, uint32_t targetNits);

// Publish summary IORegistry telemetry on GarnetDriver.
void hdrRefWhitePublishDriverSummary(GarnetDriver *driver);

}  // namespace rdna4dcn
