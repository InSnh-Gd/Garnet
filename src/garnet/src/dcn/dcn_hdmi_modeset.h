// dcn_hdmi_modeset.h: Kernel interface for DCN 4.01 HDMI 2.0 TMDS & HDMI 2.1 FRL
// runtime refresh-rate switching, SCDC scrambling/FRL training, CTA-861 AVI/HDR10
// InfoFrame updates, and rollback.
#pragma once

#include <stdint.h>

#include "dcn_hdmi_modeset_pure.h"

class GarnetDriver;

namespace rdna4dcn {

// Default-ON boot-arg latch for HDMI 2.1 FRL modeset (garnet-hdmi-frl=0 disables FRL).
bool hdmiFrlLatchedOn();

// Default-ON boot-arg latch for HDMI 2.1 HF-VSIF ALLM signaling (garnet-hdmi-allm=0 disables).
bool hdmiAllmEnabled();

// True only when the runtime HPO HDMI 2.1 FRL PHY backend is wired and ready to train links.
bool hdmiFrlPhyReady();

// Opt-in diagnostic HDMI DSC BPP override from garnet-hdmi-force-dsc=1 / garnet-hdmi-dsc-bpp=<bpp_x16>.
// Returns 0 for normal automatic selection, kHdmiDscForceAutoBpp for auto ladder, or validated bpp*16.
uint16_t hdmiDscForcedBppX16();

// Plan an HDMI 2.0 TMDS or HDMI 2.1 FRL mode using pure-integer bandwidth checks.
rdna4hdmi::HdmiModePlan planHdmiRuntimeMode(const rdna4edidmodes::DetailedTiming &target,
                                            const rdna4hdmiauto::HdmiSinkCaps &caps,
                                            const rdna4hdmiauto::ScdcProbe &scdc,
                                            uint8_t bpc,
                                            bool hdr10,
                                            uint16_t dscBppX16 = 0u,
                                            bool allowSdrBpcFallback = false,
                                            bool allowDualDsc = false,
                                            uint32_t singlePipeMaxClkKhz = 0u);

// Pre-flight DISPCLK/DPPCLK floors for a planned HDMI mode switch BEFORE shrinking
// primary DET or tearing down a live secondary plane.
bool preflightHdmiSwitchClocks(GarnetDriver *owner,
                               uint32_t otg,
                               const rdna4hdmi::HdmiModePlan &plan,
                               const rdna4hdmi::HdmiPriorLink &prior,
                               bool coldStart = false);

// Execute a runtime HDMI refresh-rate / transport switch (or cold-start secondary bringup
// when coldStart=true) on bound DCN 4.01 hardware, with automatic rollback on failure.
rdna4hdmi::HdmiSwitchResult switchHdmiRefreshRate(GarnetDriver *owner,
                                                  const rdna4hdmi::HdmiRoute &route,
                                                  const rdna4edidmodes::DetailedTiming &target,
                                                  const rdna4hdmi::HdmiModePlan &plan,
                                                  const rdna4hdmi::HdmiPriorLink &prior,
                                                  const rdna4hdmi::AviInfoParams &avi,
                                                  const rdna4modeset::HdrMeta *hdrMeta = nullptr,
                                                  bool coldStart = false);

} // namespace rdna4dcn
