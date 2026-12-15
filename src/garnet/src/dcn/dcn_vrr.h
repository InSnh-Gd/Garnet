// dcn_vrr.h: Kernel runtime controller and IORegistry telemetry publisher for
// DCN 4.01 VRR / FreeSync (default-ON capability standby; kill-switch `garnet-vrr=0`,
// explicit bench force-arm `garnet-vrr=2`).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "dcn_vrr_pure.h"

class IOService;

namespace rdna4dcn {

struct VrrRuntimeState {
	bool gateEnabled { false };
	bool osEnabled { false };
	bool forceArm { false };
	bool active { false };
	uint32_t otg { 0u };
	uint32_t dig { 0u };
	rdna4vrr::VrrCaps caps {};
	rdna4vrr::VrrTimingBounds bounds {};
	char rangeText[32] { "none" };
	char stateText[112] { "off" };
};

// Track active VRR OTG pipes globally across primary and secondary displays for strict
// FAMS2 <-> VRR mutual-exclusion arbitration.
void     vrrNotePipeActive(uint32_t otg, bool active);
uint32_t vrrActivePipeMask();
bool     vrrAnyPipeActive();

// Parse EDID/DPCD VRR capabilities and publish IORegistry telemetry on FB.
void vrrRefreshCapabilities(IOService *fb, VrrRuntimeState &st,
                            const uint8_t *edid, size_t edidLen,
                            const rdna4aux::DpcdCaps &dpcd,
                            const rdna4edidmodes::DetailedTiming *activeTiming,
                            bool isDpOutput = false,
                            bool publishAgdc = true);

// Program DCN 4.01 OTG + VPG VRR hardware when OS VRR is enabled (or force-arm=2).
bool vrrApply(IOService *fb, VrrRuntimeState &st,
              const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out,
              const rdna4edidmodes::DetailedTiming &activeTiming,
              bool publishAgdc = true);

// Cleanly disable DCN 4.01 VRR on modeset, DPMS off, sleep, or driver stop.
void vrrTeardown(IOService *fb, VrrRuntimeState &st,
                 const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out,
                 uint32_t nominalVTotal, const char *reason,
                 bool publishAgdc = true);

// Publish `Garnet,VrrRangeHz` and `Garnet,VrrState` on FB (and GarnetAGDC when publishAgdc=true).
void vrrPublishProperties(IOService *fb, const VrrRuntimeState &st, bool publishAgdc = true);

}  // namespace rdna4dcn
