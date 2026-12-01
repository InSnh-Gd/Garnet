#pragma once

#include <stdint.h>

namespace rdna4cpw {

constexpr uint32_t kWorkloadDefault = 0x01u;     // WORKLOAD_PPLIB_DEFAULT_BIT (bit 0)
constexpr uint32_t kWorkloadVr      = 0x10u;     // WORKLOAD_PPLIB_VR_BIT (bit 4; never set)
constexpr uint32_t kWorkloadCompute = 0x20u;     // WORKLOAD_PPLIB_COMPUTE_BIT (bit 5)
constexpr uint32_t kDsGfxclkMask    = 1u << 10;  // FEATURE_DS_GFXCLK_BIT
constexpr uint64_t kLeaseNs         = 1000000000ull;

enum class Mode : uint32_t {
	Auto     = 0u,
	ForceOn  = 1u,
	ForceOff = 2u,
};

enum class DsState : uint32_t {
	Unsupported = 0u,
	Enabled     = 1u,
	Suppressed  = 2u,
	CtlFailed   = 3u,
};

struct State {
	Mode     mode      { Mode::Auto };
	bool     active    { false };
	bool     dirty     { false };
	uint32_t videoReq  { 0u };                // last mask VCN asked for (0 = default)
	uint32_t applied   { kWorkloadDefault };  // last mask PMFW acknowledged
	DsState  ds        { DsState::Unsupported };
	uint64_t lastKcqNs { 0ull };
};

constexpr bool want_active(Mode m, uint64_t now, uint64_t lastKcq, bool kcqBusy) {
	if (m == Mode::ForceOn) return true;
	if (m == Mode::ForceOff) return false;
	return kcqBusy || (lastKcq != 0ull && (now < lastKcq || (now - lastKcq) < kLeaseNs));
}

constexpr uint32_t compose(uint32_t videoReq, bool active) {
	return ((videoReq ? videoReq : kWorkloadDefault) & ~kWorkloadVr) |
	       (active ? kWorkloadCompute : 0u);
}

struct Plan {
	bool     sendMask;
	uint32_t mask;
	int8_t   ds;  // -1 disable DS_GFXCLK, +1 re-enable, 0 none
};

constexpr Plan plan(const State &s, bool wantActive) {
	const uint32_t desired = compose(s.videoReq, wantActive);
	const bool sendMask = s.dirty || desired != s.applied;
	int8_t ds = 0;
	if (wantActive && s.ds == DsState::Enabled) ds = -1;
	else if (!wantActive && s.ds == DsState::Suppressed) ds = +1;
	return Plan{ sendMask, desired, ds };
}

inline void commit(State &s, const Plan &p, bool maskOk, bool dsOk) {
	const bool targetActive = (p.mask & kWorkloadCompute) != 0u;
	if (p.sendMask) {
		if (maskOk) {
			s.applied = p.mask;
			s.dirty   = false;
			s.active  = targetActive;
		} else {
			s.dirty = true;
		}
	} else {
		s.active = targetActive;
	}
	if (p.ds < 0) {
		if (!dsOk) s.ds = DsState::CtlFailed;
		else if (!p.sendMask || maskOk) s.ds = DsState::Suppressed;
	} else if (p.ds > 0) {
		s.ds = dsOk ? DsState::Enabled : DsState::CtlFailed;
	}
}

inline void on_resume(State &s) {
	s.dirty = true;
	if (s.ds == DsState::Suppressed) s.ds = DsState::Enabled;
}

}  // namespace rdna4cpw
