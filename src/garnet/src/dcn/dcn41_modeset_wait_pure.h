#pragma once

#include <stdint.h>

namespace rdna4modeset {

constexpr uint32_t kFrameVerifyMinFrames = 3u;
constexpr uint32_t kFrameVerifyCapUs     = 150000u;
constexpr uint32_t kBlankIdleFullUs      = 20000u;
constexpr uint32_t kBlankIdleSameLinkUs  = 2000u;

constexpr uint32_t frame_period_us(uint32_t refreshMilliHz) {
	if (refreshMilliHz == 0u) return kFrameVerifyCapUs;
	const uint64_t period = (1000000000ULL + static_cast<uint64_t>(refreshMilliHz) - 1ULL) /
	                        static_cast<uint64_t>(refreshMilliHz);
	return period > kFrameVerifyCapUs ? kFrameVerifyCapUs : static_cast<uint32_t>(period);
}

constexpr uint32_t frame_verify_budget_us(uint32_t refreshMilliHz) {
	if (refreshMilliHz == 0u) return kFrameVerifyCapUs;
	const uint64_t budget = static_cast<uint64_t>(frame_period_us(refreshMilliHz)) *
	                        static_cast<uint64_t>(kFrameVerifyMinFrames + 2u);
	return budget >= kFrameVerifyCapUs ? kFrameVerifyCapUs : static_cast<uint32_t>(budget);
}

constexpr uint32_t frame_verify_poll_us(uint32_t refreshMilliHz) {
	const uint32_t step = frame_period_us(refreshMilliHz) / 32u;
	return step < 50u ? 50u : (step > 500u ? 500u : step);
}

// Same-link non-DSC transitions keep PHY training and DSC state untouched, so
// only a brief idle margin after DP_VID_STREAM_STATUS drops is needed.
constexpr bool same_link_no_dsc(bool forceRetrain, uint8_t curRate, uint8_t tgtRate,
                                uint8_t curLanes, uint8_t tgtLanes,
                                bool curFec, bool tgtFec, bool curDsc, bool tgtDsc) {
	return !forceRetrain && curRate != 0u && curRate == tgtRate &&
	       curLanes != 0u && curLanes == tgtLanes &&
	       curFec == tgtFec && !curDsc && !tgtDsc;
}

constexpr uint32_t blank_idle_us(bool sameLinkNoDsc) {
	return sameLinkNoDsc ? kBlankIdleSameLinkUs : kBlankIdleFullUs;
}

// Edge-synchronised frame progression: latch tEdgeUs on the first FRAME_COUNT
// increment, then stop on the edge reaching +kFrameVerifyMinFrames.
struct FrameVerify {
	uint32_t f0 { 0u };
	uint32_t fEdge { 0u };
	uint64_t tEdgeUs { 0ULL };
	uint32_t frames { 0u };
	bool     synced { false };
};

constexpr bool frame_verify_step(FrameVerify &v, uint32_t fNow, uint64_t tNowUs) {
	if (!v.synced) {
		if (fNow == v.f0) return false;
		v.fEdge = fNow;
		v.tEdgeUs = tNowUs;
		v.frames = 0u;
		v.synced = true;
		return false;
	}
	const uint32_t df = fNow - v.fEdge;
	if (df > v.frames) v.frames = df;
	return v.frames >= kFrameVerifyMinFrames;
}

constexpr uint32_t measured_milli_hz(uint32_t frames, uint64_t dtUs) {
	if (frames == 0u || dtUs == 0ULL) return 0u;
	const uint64_t mhz = (static_cast<uint64_t>(frames) * 1000000000ULL) / dtUs;
	return mhz > 0xffffffffULL ? 0xffffffffu : static_cast<uint32_t>(mhz);
}

}  // namespace rdna4modeset
