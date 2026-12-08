// dcn_hdmi_modeset.h: Kernel interface for DCN 4.01 HDMI 2.0 TMDS & HDMI 2.1 FRL
// runtime refresh-rate switching, SCDC scrambling/FRL training, CTA-861 AVI/HDR10
// InfoFrame updates, and rollback.
#pragma once

#include <stdint.h>

#include "dcn_hdmi_modeset_pure.h"

class GarnetDriver;

namespace rdna4dcn {

// Opt-in boot-arg latch for HDMI 2.1 FRL modeset (garnet-hdmi-frl=1, default OFF).
bool hdmiFrlLatchedOn();

// True only when the runtime HPO HDMI 2.1 FRL PHY backend is wired and ready to train links.
bool hdmiFrlPhyReady();

// Plan an HDMI 2.0 TMDS or HDMI 2.1 FRL mode using pure-integer bandwidth checks.
rdna4hdmi::HdmiModePlan planHdmiRuntimeMode(const rdna4edidmodes::DetailedTiming &target,
                                            const rdna4hdmiauto::HdmiSinkCaps &caps,
                                            const rdna4hdmiauto::ScdcProbe &scdc,
                                            uint8_t bpc,
                                            bool hdr10,
                                            uint16_t dscBppX16 = 0u,
                                            bool allowSdrBpcFallback = false);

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
