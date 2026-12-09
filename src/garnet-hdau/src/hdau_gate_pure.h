// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// hdau_gate_pure.h: Static probe gating, GPU publish bind timeout decisions,
// and display-audio rate replay cache for GarnetHDAU.kext.
#pragma once

#include <stdint.h>

namespace rdna4hda {

constexpr uint32_t kGpuBindTimeoutMs = 30000u;
constexpr uint32_t kMaxAzaliaEndpoints = 6u;
constexpr uint32_t kEndpointAuto = 0xFFFFFFFFu;

enum class ProbeDeclineReason : uint8_t {
	None = 0u,
	GarnetDisabled,
	AudioDisabled,
	NoRdna4Sibling,
};

// Default-ON static probe gate: decline only on explicit garnet=0,
// garnet-audio=0, or missing same-slot RDNA 4 function 0 sibling.
// Never reads watchdog NVRAM; parked boots stay dormant via bind gating.
constexpr ProbeDeclineReason hdau_probe_gate(bool garnetPresent, uint32_t garnetVal,
                                             bool audioPresent, uint32_t audioVal,
                                             bool siblingIdOk) {
	if (garnetPresent && garnetVal == 0u) return ProbeDeclineReason::GarnetDisabled;
	if (audioPresent && audioVal == 0u) return ProbeDeclineReason::AudioDisabled;
	if (!siblingIdOk) return ProbeDeclineReason::NoRdna4Sibling;
	return ProbeDeclineReason::None;
}

constexpr bool hdau_sibling_slot_matches(uint8_t hdauBus, uint8_t hdauDev, uint8_t hdauFunc,
                                         uint8_t candBus, uint8_t candDev, uint8_t candFunc) {
	return hdauFunc != 0u && candFunc == 0u &&
	       candBus == hdauBus && candDev == hdauDev;
}

enum class BindDecision : uint8_t {
	Wait = 0u,
	Bind,
	DormantTimeout,
};

// Decide whether GarnetHDAU may touch BAR0/MMIO: bind only once a matching
// same-slot GarnetDriver publishes; otherwise stay dormant after 30 s.
constexpr BindDecision hdau_bind_decision(bool driverPublished, bool sameSlot,
                                          uint64_t elapsedMs,
                                          uint32_t timeoutMs = kGpuBindTimeoutMs) {
	if (driverPublished && sameSlot) return BindDecision::Bind;
	if (elapsedMs >= static_cast<uint64_t>(timeoutMs)) {
		return BindDecision::DormantTimeout;
	}
	return BindDecision::Wait;
}

struct RateReplayCache {
	bool valid { false };
	uint32_t sampleRateHz { 0u };
	uint32_t channels { 0u };
	uint32_t endpoint { kEndpointAuto };
};

constexpr bool hdau_rate_supported(uint32_t sampleRateHz) {
	switch (sampleRateHz) {
	case 32000u:
	case 44100u:
	case 48000u:
	case 88200u:
	case 96000u:
	case 176400u:
	case 192000u:
		return true;
	default:
		return false;
	}
}

constexpr bool hdau_rate_replay_record(RateReplayCache &cache,
                                       uint32_t sampleRateHz,
                                       uint32_t channels,
                                       uint32_t endpoint) {
	if (!hdau_rate_supported(sampleRateHz) ||
	    channels < 2u || channels > 8u || (channels & 1u) != 0u) {
		return false;
	}
	if (endpoint != kEndpointAuto && endpoint >= kMaxAzaliaEndpoints) {
		return false;
	}
	cache.valid = true;
	cache.sampleRateHz = sampleRateHz;
	cache.channels = channels;
	cache.endpoint = endpoint;
	return true;
}

constexpr void hdau_rate_replay_clear(RateReplayCache &cache) {
	cache = RateReplayCache {};
}

constexpr bool hdau_rate_replay_should_apply(const RateReplayCache &cache,
                                             bool fbMatchesGpu,
                                             bool hdauReady) {
	return cache.valid && fbMatchesGpu && hdauReady;
}

} // namespace rdna4hda
