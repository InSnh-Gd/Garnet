// dcn_audio.cpp: Kernel runtime wrapper for DCN 4.01 DP/HDMI display audio.
#include "dcn_audio.h"
#include "../amd/rdna4_log.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>

namespace rdna4dcn {

namespace {

uint64_t build_port_id(const rdna4aux::ActiveOutput &out, uint32_t endpoint) {
	return (static_cast<uint64_t>(out.isDp ? 1u : 0u) << 32) |
	       (static_cast<uint64_t>(out.otg & 0xffu) << 24) |
	       (static_cast<uint64_t>(out.dig & 0xffu) << 16) |
	       (static_cast<uint64_t>(out.link & 0xffu) << 8) |
	       static_cast<uint64_t>(endpoint & 0xffu);
}

}  // namespace

void audioPublishProperties(IOService *fb, const AudioRuntimeState &st) {
	if (!fb) return;
	fb->setProperty("Garnet,AudioState", st.stateText);
	fb->setProperty("Garnet,AudioEndpoint", static_cast<unsigned long long>(st.endpoint), 32u);
	fb->setProperty("Garnet,AudioChannelsMax",
	                static_cast<unsigned long long>(st.caps.maxChannels), 32u);

	char rateBuf[96] {};
	rdna4audio::formatSampleRates(st.caps.lpcmRateMask, rateBuf, sizeof(rateBuf));
	fb->setProperty("Garnet,AudioRatesHz", rateBuf);

	if (st.eld.valid && st.eld.length > 0u) {
		if (OSData *eldData = OSData::withBytes(st.eld.bytes,
		                                        static_cast<unsigned int>(st.eld.length))) {
			fb->setProperty("Garnet,AudioEld", eldData);
			eldData->release();
		}
	} else {
		fb->removeProperty("Garnet,AudioEld");
	}
}

void audioRefreshCapabilities(IOService *fb, AudioRuntimeState &st,
                              const uint8_t *edid, size_t edidLen,
                              const rdna4aux::ActiveOutput &out) {
	(void)rdna4audio::parseEdidAudioCaps(edid, edidLen, &st.caps);
	st.endpoint = rdna4audio::selectEndpointForOutput(out);
	st.dig = out.found ? out.dig : 0u;
	if (st.caps.audioSupported) {
		const uint8_t connType = out.isDp ? 1u : 0u;
		(void)rdna4audio::buildEld(st.caps, connType, build_port_id(out, st.endpoint), &st.eld);
	} else {
		st.eld = {};
	}

	if (!st.active) {
		if (!st.gateEnabled) {
			snprintf(st.stateText, sizeof(st.stateText),
			         "off (garnet-audio=0; sink=%s sads=%u ch=%u)",
			         st.caps.audioSupported ? "audio" : "none",
			         static_cast<unsigned>(st.caps.sadCount),
			         static_cast<unsigned>(st.caps.maxChannels));
		} else if (!st.caps.audioSupported) {
			strlcpy(st.stateText, "unsupported (no EDID audio)", sizeof(st.stateText));
		} else {
			snprintf(st.stateText, sizeof(st.stateText),
			         "ready (EP%u DIG%u sads=%u ch=%u)",
			         st.endpoint, st.dig,
			         static_cast<unsigned>(st.caps.sadCount),
			         static_cast<unsigned>(st.caps.maxChannels));
		}
	}
	audioPublishProperties(fb, st);
}

bool audioApply(IOService *fb, AudioRuntimeState &st,
                const rdna4audio::AudioHw &hw, const rdna4aux::ActiveOutput &out,
                uint64_t pixelClockHz, uint8_t dpLinkRateCode,
                const rdna4audio::AudioConfig *overrideCfg) {
	if (!st.gateEnabled) {
		audioPublishProperties(fb, st);
		return false;
	}
	if (!out.found || !st.caps.audioSupported) {
		st.active = false;
		strlcpy(st.stateText, "unsupported", sizeof(st.stateText));
		audioPublishProperties(fb, st);
		return false;
	}

	rdna4audio::AudioConfig savedCfg {};
	const rdna4audio::AudioConfig *effectiveCfg = overrideCfg;
	if (!effectiveCfg && st.hasOverride) {
		const uint8_t rateBit = rdna4audio::rateBitForHz(st.overrideRateHz);
		if (rateBit != 0u && (st.caps.lpcmRateMask & rateBit) != 0u &&
		    st.overrideChannels >= 2u && st.overrideChannels <= st.caps.maxChannels) {
			savedCfg.sampleRateHz = st.overrideRateHz;
			savedCfg.channels = st.overrideChannels;
			savedCfg.bitsPerSample = 16u;
			savedCfg.speakerAlloc = st.caps.speakerAlloc ? st.caps.speakerAlloc : 0x01u;
			savedCfg.endpoint = rdna4audio::selectEndpointForOutput(out);
			effectiveCfg = &savedCfg;
		} else {
			st.hasOverride = false;
		}
	}

	const rdna4audio::ProgramResult r =
	    rdna4audio::configureDisplayAudio(hw, out, st.caps, pixelClockHz,
	                                      dpLinkRateCode, effectiveCfg);
	if (!r.ok) {
		st.active = false;
		snprintf(st.stateText, sizeof(st.stateText),
		         "error (DIG%u EP%u)", out.dig, rdna4audio::selectEndpointForOutput(out));
		audioPublishProperties(fb, st);
		return false;
	}

	if (overrideCfg) {
		st.hasOverride = true;
		st.overrideRateHz = overrideCfg->sampleRateHz;
		st.overrideChannels = overrideCfg->channels;
	}
	st.active = true;
	st.azaliaProgrammed = r.azaliaProgrammed;
	st.endpoint = r.endpoint;
	st.dig = r.dig;
	st.sampleRateHz = r.sampleRateHz;
	st.acrN = r.acrN;
	st.acrCts = r.acrCts;
	st.dpAudN = r.dpAudN;

	const uint32_t activeChannels = effectiveCfg ? effectiveCfg->channels
	                                             : st.caps.maxChannels;
	if (out.isDp) {
		snprintf(st.stateText, sizeof(st.stateText),
		         "active (DP DIG%u EP%u %uHz %uch N=0x%x eld=%zuB)",
		         r.dig, r.endpoint, r.sampleRateHz,
		         static_cast<unsigned>(activeChannels), r.dpAudN, st.eld.length);
	} else {
		snprintf(st.stateText, sizeof(st.stateText),
		         "active (HDMI DIG%u EP%u %uHz %uch N=%u CTS=%u eld=%zuB)",
		         r.dig, r.endpoint, r.sampleRateHz,
		         static_cast<unsigned>(activeChannels), r.acrN, r.acrCts, st.eld.length);
	}
	::amdgpu::rdna4_logf("primaryfb: display audio %s (azalia=%u)",
	                     st.stateText, r.azaliaProgrammed ? 1u : 0u);
	audioPublishProperties(fb, st);
	return true;
}

void audioTeardown(IOService *fb, AudioRuntimeState &st,
                   const rdna4audio::AudioHw &hw, const rdna4aux::ActiveOutput &out,
                   const char *reason) {
	const bool wasActive = st.active;
	if (wasActive && out.found) {
		(void)rdna4audio::disableDisplayAudio(hw, out, st.endpoint);
		::amdgpu::rdna4_logf("primaryfb: display audio disabled (%s, DIG%u EP%u)",
		                     reason ? reason : "teardown", st.dig, st.endpoint);
	}
	st.active = false;
	st.azaliaProgrammed = false;
	if (!st.gateEnabled) {
		snprintf(st.stateText, sizeof(st.stateText), "off (garnet-audio=0)");
	} else {
		snprintf(st.stateText, sizeof(st.stateText), "inactive (%s)",
		         reason ? reason : "teardown");
	}
	audioPublishProperties(fb, st);
}

}  // namespace rdna4dcn
