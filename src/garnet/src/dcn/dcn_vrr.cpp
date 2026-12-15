// dcn_vrr.cpp: Kernel runtime wrapper for DCN 4.01 VRR / FreeSync timing & SDP control.
#include "dcn_vrr.h"
#include "dcn.hpp"
#include "agdc_service.hpp"
#include "../amd/rdna4_log.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>

namespace rdna4dcn {

namespace {
volatile uint32_t gVrrActivePipeMask = 0u;
}  // namespace

void vrrNotePipeActive(uint32_t otg, bool active) {
	if (otg >= rdna4vrr::kMaxOtgInstances) return;
	const uint32_t bit = 1u << otg;
	if (active) {
		(void)__atomic_fetch_or(&gVrrActivePipeMask, bit, __ATOMIC_SEQ_CST);
	} else {
		(void)__atomic_fetch_and(&gVrrActivePipeMask, ~bit, __ATOMIC_SEQ_CST);
	}
}

uint32_t vrrActivePipeMask() {
	return __atomic_load_n(&gVrrActivePipeMask, __ATOMIC_SEQ_CST) & rdna4vrr::kAllOtgPipesMask;
}

bool vrrAnyPipeActive() {
	return vrrActivePipeMask() != 0u;
}

void vrrPublishProperties(IOService *fb, const VrrRuntimeState &st, bool publishAgdc) {
	const uint32_t minHz = st.caps.supported ? st.caps.vMinHz : 0u;
	const uint32_t maxHz = st.caps.supported ? st.caps.vMaxHz : 0u;
	if (fb) {
		fb->setProperty("Garnet,VrrRangeHz", st.rangeText);
		fb->setProperty("Garnet,VrrState", st.stateText);
		fb->setProperty("Garnet,VrrMinHz", static_cast<unsigned long long>(minHz), 32u);
		fb->setProperty("Garnet,VrrMaxHz", static_cast<unsigned long long>(maxHz), 32u);
		fb->setProperty("Garnet,VrrActive", st.active);
		fb->setProperty("Garnet,VrrLfcEligible", st.bounds.valid && st.bounds.lfcEligible);
	}
	if (publishAgdc) {
		agdcPublishVrrProperties(st.rangeText, st.stateText, minHz, maxHz, st.active);
	}
}

void vrrRefreshCapabilities(IOService *fb, VrrRuntimeState &st,
                            const uint8_t *edid, size_t edidLen,
                            const rdna4aux::DpcdCaps &dpcd,
                            const rdna4edidmodes::DetailedTiming *activeTiming,
                            bool isDpOutput,
                            bool publishAgdc) {
	const bool dpAdaptive = dpcd.valid && dpcd.msaTimingParIgnore;
	const bool dpAsSdp = dpAdaptive && dpcd.adaptiveSyncSdpSupported;
	(void)rdna4vrr::parseEdidVrrCaps(edid, edidLen, &st.caps, dpAdaptive, dpAsSdp, isDpOutput);
	if (st.caps.supported) {
		snprintf(st.rangeText, sizeof(st.rangeText), "%u-%u", st.caps.vMinHz, st.caps.vMaxHz);
		if (activeTiming) {
			st.bounds = rdna4vrr::computeVrrTimingBounds(*activeTiming, st.caps);
		} else {
			st.bounds = {};
		}
	} else {
		strlcpy(st.rangeText, "none", sizeof(st.rangeText));
		st.bounds = {};
	}

	if (!st.active) {
		if (!st.gateEnabled) {
			snprintf(st.stateText, sizeof(st.stateText),
			         "off (garnet-vrr=0; range=%s src=%s)",
			         st.rangeText, rdna4vrr::sourceName(st.caps.source));
		} else if (!st.caps.supported) {
			strlcpy(st.stateText,
			        (isDpOutput && !dpAdaptive)
			            ? "unsupported (DP sink lacks MSA_TIMING_PAR_IGNORE)"
			            : "unsupported (no EDID VRR range)",
			        sizeof(st.stateText));
		} else if (!st.bounds.valid) {
			snprintf(st.stateText, sizeof(st.stateText),
			         "standby (range=%s outside active mode)", st.rangeText);
		} else if (!rdna4vrr::should_arm_hardware(st.gateEnabled, st.osEnabled, st.forceArm)) {
			snprintf(st.stateText, sizeof(st.stateText),
			         "standby (%u-%uHz ready; OS VRR inactive)",
			         st.bounds.effectiveMinHz, st.bounds.effectiveMaxHz);
		} else {
			snprintf(st.stateText, sizeof(st.stateText),
			         "ready (%u-%uHz vtotal=%u..%u lfc=%u)",
			         st.bounds.effectiveMinHz, st.bounds.effectiveMaxHz,
			         st.bounds.vTotalMin, st.bounds.vTotalMax,
			         st.bounds.lfcEligible ? 1u : 0u);
		}
	}
	vrrPublishProperties(fb, st, publishAgdc);
}

bool vrrApply(IOService *fb, VrrRuntimeState &st,
              const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out,
              const rdna4edidmodes::DetailedTiming &activeTiming,
              bool publishAgdc) {
	if (!st.gateEnabled) {
		vrrPublishProperties(fb, st, publishAgdc);
		return false;
	}
	if (!out.found || !st.caps.supported) {
		if (st.active) vrrNotePipeActive(st.otg, false);
		st.active = false;
		if (publishAgdc) vrrPacingDisableForOtg(st.otg);
		if (!out.found) {
			strlcpy(st.stateText, "unsupported (no active output)", sizeof(st.stateText));
		} else if (out.isDp && !st.caps.dpAdaptiveSyncCapable) {
			strlcpy(st.stateText, "unsupported (DP sink lacks MSA_TIMING_PAR_IGNORE)", sizeof(st.stateText));
		} else {
			strlcpy(st.stateText, "unsupported (no EDID VRR range)", sizeof(st.stateText));
		}
		vrrPublishProperties(fb, st, publishAgdc);
		return false;
	}

	st.bounds = rdna4vrr::computeVrrTimingBounds(activeTiming, st.caps);
	if (!st.bounds.valid) {
		if (st.active) vrrNotePipeActive(st.otg, false);
		st.active = false;
		if (publishAgdc) vrrPacingDisableForOtg(out.otg);
		snprintf(st.stateText, sizeof(st.stateText),
		         "standby (range=%s outside active mode)", st.rangeText);
		vrrPublishProperties(fb, st, publishAgdc);
		return false;
	}

	// Keep hardware OTG/DPCD idle (preserving FAMS2/UCLK power states) until OS VRR is active.
	if (!rdna4vrr::should_arm_hardware(st.gateEnabled, st.osEnabled, st.forceArm)) {
		if (st.active) vrrNotePipeActive(st.otg, false);
		st.active = false;
		if (publishAgdc) vrrPacingDisableForOtg(out.otg);
		snprintf(st.stateText, sizeof(st.stateText),
		         "standby (%u-%uHz ready; OS VRR inactive)",
		         st.bounds.effectiveMinHz, st.bounds.effectiveMaxHz);
		vrrPublishProperties(fb, st, publishAgdc);
		return false;
	}

	// Refuse to arm VRR if live OTG_V_TOTAL does not match activeTiming (e.g. boot firmware timing).
	if (!rdna4vrr::liveOtgVTotalMatches(hw, out.otg, st.bounds.nominalVTotal)) {
		if (st.active) vrrNotePipeActive(st.otg, false);
		st.active = false;
		if (publishAgdc) vrrPacingDisableForOtg(out.otg);
		snprintf(st.stateText, sizeof(st.stateText),
		         "standby (live timing mismatch; expected vtotal=%u)", st.bounds.nominalVTotal);
		::amdgpu::rdna4_logf("dcn-vrr: %s (OTG%u)", st.stateText, out.otg);
		vrrPublishProperties(fb, st, publishAgdc);
		return false;
	}

	const rdna4vrr::VrrHwResult r =
	    rdna4vrr::configureVrrHardware(hw, out, st.caps, st.bounds, /*forceLockOnEvent=*/false);
	if (!r.ok) {
		if (st.active) vrrNotePipeActive(st.otg, false);
		st.active = false;
		if (publishAgdc) vrrPacingDisableForOtg(out.otg);
		snprintf(st.stateText, sizeof(st.stateText),
		         "error (OTG%u DIG%u)", out.otg, out.dig);
		vrrPublishProperties(fb, st, publishAgdc);
		return false;
	}

	if (st.active && st.otg != r.otg) {
		vrrNotePipeActive(st.otg, false);
	}
	st.active = true;
	st.otg = r.otg;
	st.dig = r.dig;
	vrrNotePipeActive(r.otg, true);
	if (publishAgdc) {
		vrrPacingConfigure(r.otg, st.bounds.effectiveMinHz, st.bounds.effectiveMaxHz,
		                   st.bounds.vTotalMin, st.bounds.vTotalMax, st.bounds.nominalVTotal,
		                   activeTiming.pixelClockHz, activeTiming.hTotal());
	}
	snprintf(st.stateText, sizeof(st.stateText),
	         "active (%s OTG%u DIG%u %u-%uHz vtotal=%u..%u lfc=%u asSdp=%u)",
	         out.isDp ? "DP" : "HDMI", r.otg, r.dig,
	         st.bounds.effectiveMinHz, st.bounds.effectiveMaxHz,
	         st.bounds.vTotalMin, st.bounds.vTotalMax,
	         st.bounds.lfcEligible ? 1u : 0u,
	         (out.isDp && st.caps.dpAdaptiveSyncSdpSupported) ? 1u : 0u);
	::amdgpu::rdna4_logf("dcn-vrr: %s", st.stateText);
	vrrPublishProperties(fb, st, publishAgdc);
	return true;
}

void vrrTeardown(IOService *fb, VrrRuntimeState &st,
                 const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out,
                 uint32_t nominalVTotal, const char *reason,
                 bool publishAgdc) {
	const bool wasActive = st.active;
	const uint32_t prevOtg = st.otg;
	if (publishAgdc) {
		vrrPacingDisableForOtg(prevOtg);
	}
	if (wasActive && out.found) {
		(void)rdna4vrr::disableVrrHardware(hw, out, nominalVTotal);
		::amdgpu::rdna4_logf("dcn-vrr: disabled (%s, OTG%u DIG%u)",
		                     reason ? reason : "teardown", st.otg, st.dig);
	}
	if (wasActive) {
		vrrNotePipeActive(prevOtg, false);
	}
	st.active = false;
	if (!st.gateEnabled) {
		snprintf(st.stateText, sizeof(st.stateText), "off (garnet-vrr=0; range=%s)", st.rangeText);
	} else {
		snprintf(st.stateText, sizeof(st.stateText), "inactive (%s; range=%s)",
		         reason ? reason : "teardown", st.rangeText);
	}
	vrrPublishProperties(fb, st, publishAgdc);
}

}  // namespace rdna4dcn
