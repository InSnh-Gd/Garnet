#pragma once

#include "dcn41_modeset.h"

namespace rdna4cold {

constexpr uint32_t kDccgGateDisable5 = 0x0069u;
constexpr uint32_t kDomain0PgConfig = 0x0080u;
constexpr uint32_t kPlanePollLimit = 2000u;

struct Fault {
	uint32_t segment { 0u };
	uint32_t offset { 0u };
	bool lost { false };
};

template <typename Ops>
struct Guard {
	const Ops &source;
	Fault &fault;

	uint32_t read(uint32_t segment, uint32_t offset) {
		if (fault.lost) return UINT32_MAX;
		const uint32_t value = source.rdSeg(source.cookie, segment, offset);
		if (value == UINT32_MAX) fault = { segment, offset, true };
		return value;
	}

	Ops registers() {
		Ops ops = source;
		ops.cookie = this;
		if (source.rdSeg) ops.rdSeg = [](void *ctx, uint32_t segment, uint32_t offset) {
			return static_cast<Guard *>(ctx)->read(segment, offset);
		};
		if (source.wrSeg) ops.wrSeg = [](void *ctx, uint32_t segment, uint32_t offset, uint32_t value) {
			auto &guard = *static_cast<Guard *>(ctx);
			return !guard.fault.lost && guard.source.wrSeg(guard.source.cookie, segment, offset, value);
		};
		if (source.delayUs) ops.delayUs = [](void *ctx, uint32_t us) {
			auto &guard = *static_cast<Guard *>(ctx);
			if (!guard.fault.lost) guard.source.delayUs(guard.source.cookie, us);
		};
		return ops;
	}

	Ops link_ops() {
		Ops ops = registers();
		if (source.nowUs) ops.nowUs = [](void *ctx) {
			const auto &src = static_cast<Guard *>(ctx)->source;
			return src.nowUs(src.cookie);
		};
		if (source.raiseClocks) ops.raiseClocks = [](void *ctx, uint32_t disp, uint32_t dpp) {
			auto &guard = *static_cast<Guard *>(ctx);
			return !guard.fault.lost && guard.source.raiseClocks(guard.source.cookie, disp, dpp);
		};
		if (source.dmubSubmit) ops.dmubSubmit = [](void *ctx, const uint32_t *cmd) {
			auto &guard = *static_cast<Guard *>(ctx);
			return !guard.fault.lost && guard.source.dmubSubmit(guard.source.cookie, cmd);
		};
		return ops;
	}
};

template <typename Ops>
inline bool update(const Ops &hw, uint32_t segment, uint32_t offset, uint32_t mask, uint32_t value) {
	const uint32_t old = hw.rdSeg(hw.cookie, segment, offset);
	return old != UINT32_MAX && hw.wrSeg(hw.cookie, segment, offset, (old & ~mask) | (value & mask));
}

template <typename Ops>
inline bool power_plane(const Ops &hw, uint32_t pipe, uint32_t &status) {
	using namespace rdna4modeset;
	if (pipe >= 4u) return false;
	const uint32_t root = 1u << pipe;
	const uint32_t gates = hw.rdSeg(hw.cookie, 1u, kSeg1DccgGateDisable6);
	if (gates == UINT32_MAX) return false;
	if (!(gates & root)) {
		if (!hw.wrSeg(hw.cookie, 1u, kSeg1DccgGateDisable6, gates | root)) return false;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	const uint32_t config = kDomain0PgConfig + pipe * 2u;
	status = hw.rdSeg(hw.cookie, 2u, config + 1u);
	if (status == UINT32_MAX) return false;
	if ((status >> 30) == 0u) return true;
	const uint32_t cfg = hw.rdSeg(hw.cookie, 2u, config);
	if (cfg == UINT32_MAX) return false;
	const uint32_t request = hw.rdSeg(hw.cookie, 2u, kSeg2DcIpReqCntl);
	if (request == UINT32_MAX) return false;
	const bool enable = !(request & 1u);
	if (enable && !hw.wrSeg(hw.cookie, 2u, kSeg2DcIpReqCntl, request | 1u)) return false;
	const bool issued = hw.wrSeg(hw.cookie, 2u, config, (cfg & ~0x100u) | 1u);
	if (issued) {
		for (uint32_t poll = 0u; poll < kPlanePollLimit; ++poll) {
			status = hw.rdSeg(hw.cookie, 2u, config + 1u);
			if (status == UINT32_MAX) return false;
			if ((status >> 30) == 0u) break;
			if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
		}
	}
	if (enable && !update(hw, 2u, kSeg2DcIpReqCntl, 1u, 0u)) return false;
	return issued && (status >> 30) == 0u;
}

struct DioClocks {
	uint32_t added5 { 0u };
	uint32_t added6 { 0u };
	uint32_t savedLink { 0u };
	uint32_t savedFe { 0u };
	uint32_t savedBeClock { 0u };
	uint32_t savedBeEnable { 0u };
	uint32_t savedRoute { 0u };
	bool linkSet { false };
	bool feSet { false };
	bool beClockSet { false };
	bool beEnabled { false };
	bool routed { false };

	// Pre-PHY setup: ungate DCCG DIO/DIG root clocks while keeping SYMCLK on
	// REFCLK (bit 0 == 0), then bind DIG_BE on REFCLK. Switching SYMCLK onto
	// PHYPLL before DMUB/PHY bringup locks DIG_BE MMIO on a stopped clock.
	template <typename Ops>
	bool enable(const Ops &hw, uint32_t link, uint32_t dig, uint32_t hpd, uint32_t mode) {
		using namespace rdna4modeset;
		const uint32_t roots5 = (1u << (18u + link)) | (1u << (24u + dig));
		const uint32_t roots6 = 1u << 24;
		const uint32_t gates6 = hw.rdSeg(hw.cookie, 1u, kSeg1DccgGateDisable6);
		if (gates6 == UINT32_MAX || !hw.wrSeg(hw.cookie, 1u, kSeg1DccgGateDisable6, gates6 | roots6)) return false;
		added6 = roots6 & ~gates6;
		const uint32_t gates5 = hw.rdSeg(hw.cookie, 1u, kDccgGateDisable5);
		if (gates5 == UINT32_MAX || !hw.wrSeg(hw.cookie, 1u, kDccgGateDisable5, gates5 | roots5)) return false;
		added5 = roots5 & ~gates5;
		return bind(hw, link, dig, hpd, mode);
	}

	// Post-PHY bringup: switch SYMCLK[link] from REFCLK onto live PHYPLL and
	// route SYMCLK_FE[dig] from link. Idempotent across repeated calls.
	template <typename Ops>
	bool enable_symclk(const Ops &hw, uint32_t link, uint32_t dig) {
		using namespace rdna4modeset;
		const uint32_t linkVal = hw.rdSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + link);
		if (linkVal == UINT32_MAX || !hw.wrSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + link, linkVal | 1u)) return false;
		if (!linkSet) savedLink = linkVal;
		linkSet = true;
		const uint32_t feVal = hw.rdSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + dig);
		if (feVal == UINT32_MAX || !hw.wrSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + dig,
		                                      (feVal & ~0x710u) | (link << 8) | 0x10u)) return false;
		if (!feSet) savedFe = feVal;
		feSet = true;
		return true;
	}

	template <typename Ops>
	bool bind(const Ops &hw, uint32_t link, uint32_t dig, uint32_t hpd, uint32_t mode) {
		using namespace rdna4modeset;
		const uint32_t base = link * kSeg2DigStride;
		const uint32_t clock = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeClkCntl + base);
		if (clock == UINT32_MAX || !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0BeClkCntl + base,
		                                   (clock & ~0x17u) | 0x10u | mode)) return false;
		if (!beClockSet) savedBeClock = clock;
		beClockSet = true;
		const uint32_t enable = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeEnCntl + base);
		if (enable == UINT32_MAX || !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0BeEnCntl + base, enable | 1u)) return false;
		if (!beEnabled) savedBeEnable = enable;
		beEnabled = true;
		const uint32_t route = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeCntl + base);
		if (route == UINT32_MAX || !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0BeCntl + base,
		                                    (route & ~0x70007f00u) | (hpd << 28) | (0x100u << dig))) return false;
		if (!routed) savedRoute = route;
		routed = true;
		return true;
	}

	template <typename Ops>
	void restore(const Ops &hw, uint32_t link, uint32_t dig) const {
		using namespace rdna4modeset;
		const uint32_t base = link * kSeg2DigStride;
		// Return SYMCLK to REFCLK before touching DIG_BE so rollback stays
		// clocked even if PHYPLL has already stopped or is about to stop.
		if (feSet) update(hw, 1u, kSeg1SymClkAClkEn + dig, 0x710u, savedFe);
		if (linkSet) update(hw, 1u, kSeg1SymClkAClkEn + link, 1u, savedLink);
		if (routed) update(hw, 2u, kSeg2Dig0BeCntl + base, 0x70007f00u, savedRoute);
		if (beEnabled) update(hw, 2u, kSeg2Dig0BeEnCntl + base, 1u, savedBeEnable);
		if (beClockSet) update(hw, 2u, kSeg2Dig0BeClkCntl + base, 0x17u, savedBeClock);
		if (added5) update(hw, 1u, kDccgGateDisable5, added5, 0u);
		if (added6) update(hw, 1u, kSeg1DccgGateDisable6, added6, 0u);
	}
};

}
