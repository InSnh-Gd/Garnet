// dcn_hdmi_modeset_test.cpp: Host tests for DCN 4.01 HDMI 2.0 TMDS (>340 MHz SCDC
// scrambling + 1/40 clock ratio), HDMI 2.1 FRL (3x3..4x12 Gbps) mode selection,
// CTA-861 AVI & HDR10 InfoFrame packing, FRL link training, runtime refresh-rate
// switching (60/120/144/240 Hz, SDR & HDR10), and atomic rollback on failure.
#include <array>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>

#include "dcn41_allow_ranges.h"
#include "dcn_hdmi_modeset_pure.h"

namespace {

int gChecks = 0;
int gFailed = 0;

void expect(bool cond, const char *what) {
	++gChecks;
	if (!cond) {
		++gFailed;
		std::printf("FAIL: %s\n", what);
	}
}

bool abs_in_allowlist(uint32_t absDw) {
	for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
		if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
		if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
	}
	return false;
}

rdna4edidmodes::DetailedTiming make_timing(uint32_t w, uint32_t h, uint32_t hBlank, uint32_t vBlank,
                                           uint64_t pclkHz) {
	rdna4edidmodes::DetailedTiming t {};
	t.width = w;
	t.height = h;
	t.hBlank = hBlank;
	t.vBlank = vBlank;
	t.hSyncOffset = 48u;
	t.hSyncWidth = 32u;
	t.vSyncOffset = 3u;
	t.vSyncWidth = 5u;
	t.pixelClockHz = pclkHz;
	t.hPositive = true;
	t.vPositive = false;
	t.interlaced = false;
	return t;
}

rdna4hdmiauto::HdmiSinkCaps make_hdmi21_caps(uint8_t maxFrlCode = 6u, uint32_t maxTmdsKhz = 600000u) {
	rdna4hdmiauto::HdmiSinkCaps c {};
	c.valid = true;
	c.isHdmi = true;
	c.hasHfVsdb = true;
	c.scdcPresent = true;
	c.maxFrlRateCode = maxFrlCode;
	c.maxTmdsClockKhz = maxTmdsKhz;
	return c;
}

rdna4hdmiauto::ScdcProbe make_scdc_ok() {
	rdna4hdmiauto::ScdcProbe s {};
	s.attempted = true;
	s.readable = true;
	s.sinkVersion = 1u;
	return s;
}

struct FakeHdmiHw {
	std::map<uint32_t, uint32_t> regs;
	std::map<uint8_t, uint8_t> scdc;
	std::vector<uint32_t> dmubHeaders;
	std::vector<std::array<uint32_t, 16>> dmubCmds;
	uint32_t vpgSlots[16][9] {};
	uint32_t vpgIndex { 0u };
	uint64_t nowUsVal { 1000000ULL };
	uint64_t activeFramePeriodUs { 16667ULL }; // default 60 Hz
	uint64_t lastFrameUs { 1000000ULL };
	uint32_t frameCounter { 100u };
	uint32_t otgIdx { 2u };
	uint32_t digIdx { 3u };
	bool sawHazard { false };
	bool sawDisallowed { false };
	bool forceUnderflow { false };
	bool strictColdStartHw { false };
	bool failRaiseClocks { false };
	bool failOtgEnable { false };
	uint32_t failDmubOnCall { 0u }; // 1-based call index to fail, 0 = never
	uint32_t raiseClockCalls { 0u };
	uint32_t lastDispClkKhz { 0u };
	uint32_t lastDppClkKhz { 0u };
	bool raiseClocksBeforeAnyWrite { false };
	bool injectConcurrentIpReqBit { false };

	// FRL training script
	struct FrlStep {
		uint8_t ltp01;
		uint8_t ltp23;
	};
	std::vector<FrlStep> frlScript;
	size_t frlStepCursor { 0u };
	bool fltReady { true };
	bool frlStartAck { true };
	uint8_t lastPhyAction { 0u };
	uint8_t lastPhyRate { 0u };
	uint8_t lastPhyFfe { 0u };
	uint32_t writeCount { 0u };
	struct Gen0Write {
		uint32_t frame;
		uint32_t val;
	};
	std::vector<Gen0Write> gen0Writes;

	static uint32_t segBase(uint32_t segIdx) {
		return (segIdx < 5u) ? dcn41_allow_expected_segs[segIdx] : 0xFFFFFFFFu;
	}

	void init_active_route(uint32_t otg, uint32_t dig, uint32_t link, const rdna4edidmodes::DetailedTiming &cur) {
		otgIdx = otg;
		digIdx = dig;
		const uint32_t seg1 = segBase(1u);
		const uint32_t seg2 = segBase(2u);
		const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = otg * rdna4modeset::kSeg2OdmStride;
		const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
		const uint32_t be = link * rdna4modeset::kSeg2DigStride;

		rdna4modeset::TimingRegs tr {};
		(void)rdna4modeset::computeTimingRegs(cur, 100000000u, 680u, 300u, &tr);
		regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob] = tr.hTotal;
		regs[seg2 + rdna4modeset::kSeg2Otg0HBlankSE + ob] = tr.hBlankSE;
		regs[seg2 + rdna4modeset::kSeg2Otg0HSyncA + ob] = tr.hSyncA;
		regs[seg2 + rdna4modeset::kSeg2Otg0HSyncACntl + ob] = tr.hSyncACntl;
		regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + ob] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Otg0VTotal + ob] = tr.vTotal;
		regs[seg2 + rdna4modeset::kSeg2Otg0VTotalMin + ob] = tr.vTotalMin;
		regs[seg2 + rdna4modeset::kSeg2Otg0VTotalMax + ob] = tr.vTotalMax;
		regs[seg2 + rdna4modeset::kSeg2Otg0VBlankSE + ob] = tr.vBlankSE;
		regs[seg2 + rdna4modeset::kSeg2Otg0VSyncA + ob] = tr.vSyncA;
		regs[seg2 + rdna4modeset::kSeg2Otg0VSyncACntl + ob] = tr.vSyncACntl;
		regs[seg2 + rdna4modeset::kSeg2Otg0VStartup + ob] = tr.vStartup;
		regs[seg2 + rdna4modeset::kSeg2Otg0VUpdate + ob] = 680u;
		regs[seg2 + rdna4modeset::kSeg2Otg0VReady + ob] = 300u;
		regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] = 0x00010001u; // MASTER_EN | CURRENT_MASTER_EN
		regs[seg2 + rdna4modeset::kSeg2Vtg0Control + otg] = 0u;
		regs[seg2 + rdna4modeset::kSeg2OptcInGlobal + odmB] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + otg * rdna4modeset::kSeg2FmtStride] = 0u;
		regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + dig] = ((link & 7u) << 8) | 0x10u;
		regs[seg2 + rdna4modeset::kSeg2Dig0FeCntl + db] = (otg & 7u) | ((otg & 7u) << 4) | 0x100u;
		regs[seg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db] = (1u << 11) | 0x13u; // SYMCLK_ON + HDMI
		regs[seg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] = 1u;
		regs[seg2 + rdna4modeset::kSeg2Dig0ClockPattern + db] = 0x1Fu;
		regs[seg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] = (1u << 20) | (7u << 2) | 1u;
		regs[seg2 + rdna4modeset::kSeg2Dig0BeCntl + be] = (1u << (8u + dig));
		regs[seg2 + rdna4modeset::kSeg2Dig0StreamMap + dig] = link;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiControl + db] = rdna4hdmi::kHdmiCtrlPacketGenV1 |
		                                                  rdna4hdmi::kHdmiCtrlScrambleEnBit |
		                                                  rdna4hdmi::kHdmiCtrlClkRatio40Bit;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiGc + db] = 0u;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 + db] = rdna4hdmi::kHdmiGen0SendBit | rdna4hdmi::kHdmiGen0ContBit;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl1 + db] = 2u;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl2 + db] = 0u;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiDbCtrl + db] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Vpg0MemPwr + db] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Vpg0Status + db] = 0u;
		scdc[rdna4hdmi::kScdcSinkVersion] = 1u;
		scdc[rdna4hdmi::kScdcTmdsConfig] = rdna4hdmi::kScdcTmdsScrambleEn | rdna4hdmi::kScdcTmdsBitClkRatio40;
		scdc[rdna4hdmi::kScdcConfig1] = 0u;
		scdc[rdna4hdmi::kScdcStatusFlags0] = fltReady ? rdna4hdmi::kScdcStatFltReady : 0u;
	}

	static uint32_t rd(void *c, uint32_t segIdx, uint32_t off) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		const uint32_t absDw = segBase(segIdx) + off;
		if (absDw == 0x000052efu) s->sawHazard = true;
		const uint32_t seg2 = segBase(2u);
		const uint32_t ob = s->otgIdx * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = s->otgIdx * rdna4modeset::kSeg2OdmStride;
		if (absDw == seg2 + rdna4modeset::kSeg2Otg0StatusFrame + ob) {
			if (s->activeFramePeriodUs > 0ULL && s->nowUsVal >= s->lastFrameUs) {
				const uint64_t adv = (s->nowUsVal - s->lastFrameUs) / s->activeFramePeriodUs;
				if (adv > 0ULL) {
					s->frameCounter += static_cast<uint32_t>(adv);
					s->lastFrameUs += adv * s->activeFramePeriodUs;
				}
			}
			return s->frameCounter;
		}
		if (absDw == seg2 + rdna4modeset::kSeg2OptcInGlobal + odmB && s->forceUnderflow) {
			return 0x00002400u;
		}
		auto it = s->regs.find(absDw);
		return (it != s->regs.end()) ? it->second : 0u;
	}

	static bool wr(void *c, uint32_t segIdx, uint32_t off, uint32_t val) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		const uint32_t absDw = segBase(segIdx) + off;
		if (absDw == 0x000052efu) {
			s->sawHazard = true;
			return false;
		}
		if (!abs_in_allowlist(absDw)) {
			s->sawDisallowed = true;
			return false;
		}
		const uint32_t seg2 = segBase(2u);
		const uint32_t ob = s->otgIdx * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = s->otgIdx * rdna4modeset::kSeg2OdmStride;
		const uint32_t db = s->digIdx * rdna4modeset::kSeg2DigStride;

		// Emulate DOMAIN<otg>_PG ungate + concurrent bit on DC_IP_REQUEST_CNTL.
		if (absDw == seg2 + rdna4hdmiauto::kSeg2Domain0PgConfig + s->otgIdx * 2u) {
			if ((val & 1u) != 0u && (val & (1u << 8)) == 0u) {
				s->regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + s->otgIdx * 2u] = 0u;
				if (s->injectConcurrentIpReqBit) {
					s->regs[seg2 + rdna4modeset::kSeg2DcIpReqCntl] |= (1u << 4);
				}
			}
		}
		// Emulate OPTC_INPUT_CLOCK_CONTROL CLK_ON[2] and OTG_CLOCK_CONTROL CLK_ON[8].
		if (absDw == seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB) {
			val = (val & ~4u) | (((val & 3u) == 3u) ? 4u : 0u);
		}
		if (absDw == seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob) {
			val = (val & ~(1u << 8)) | (((val & 3u) == 3u) ? (1u << 8) : 0u);
		}
		// Emulate OTG CURRENT_MASTER_EN[16] following MASTER_EN[0].
		// In strictColdStartHw mode, require VTG_ENABLE[31], OPTC CLK_ON[2], OTG CLK_ON[8],
		// OPP_PIPE_CONTROL[0], and DOMAIN_PG powered-on before OTG MASTER_EN latches.
		if (absDw == seg2 + rdna4modeset::kSeg2Otg0Control + ob) {
			bool canEnable = ((val & 1u) != 0u) && !s->failOtgEnable;
			if (canEnable && s->strictColdStartHw) {
				const uint32_t vtg = s->regs[seg2 + rdna4modeset::kSeg2Vtg0Control + s->otgIdx];
				const uint32_t optcClk = s->regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB];
				const uint32_t otgClk = s->regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob];
				const uint32_t opp = s->regs[seg2 + rdna4hdmiauto::kSeg2OppPipe0Control +
				                             s->otgIdx * rdna4hdmiauto::kSeg2OppPipeStride];
				const uint32_t pgStat = s->regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + s->otgIdx * 2u];
				if ((vtg & (1u << 31)) == 0u || (optcClk & 4u) == 0u ||
				    (otgClk & (1u << 8)) == 0u || (opp & 1u) == 0u ||
				    ((pgStat >> 30) & 3u) != 0u) {
					canEnable = false;
				}
			}
			val = (val & ~(1u << 16)) | (canEnable ? (1u << 16) : 0u);
		}
		// Emulate FIFO_RESET_DONE[20] on FIFO_RESET[1]
		if (absDw == seg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db && (val & 2u) != 0u) {
			val |= (1u << 20);
		}
		// Capture VPG SRAM writes
		if (absDw == seg2 + rdna4modeset::kSeg2Vpg0AccessCtrl + db) {
			s->vpgIndex = val & 0xFFu;
		} else if (absDw == seg2 + rdna4modeset::kSeg2Vpg0PacketData + db) {
			const uint32_t slot = s->vpgIndex / 9u;
			const uint32_t dw = s->vpgIndex % 9u;
			if (slot < 16u && dw < 9u) s->vpgSlots[slot][dw] = val;
			++s->vpgIndex;
		}
		s->regs[absDw] = val;
		++s->writeCount;
		if (absDw == seg2 + rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 + db) {
			if (s->activeFramePeriodUs > 0ULL && s->nowUsVal >= s->lastFrameUs) {
				const uint64_t adv = (s->nowUsVal - s->lastFrameUs) / s->activeFramePeriodUs;
				if (adv > 0ULL) {
					s->frameCounter += static_cast<uint32_t>(adv);
					s->lastFrameUs += adv * s->activeFramePeriodUs;
				}
			}
			s->gen0Writes.push_back({ s->frameCounter, val });
		}
		return true;
	}

	static uint64_t now(void *c) {
		return static_cast<FakeHdmiHw *>(c)->nowUsVal;
	}

	static void delay(void *c, uint32_t us) {
		static_cast<FakeHdmiHw *>(c)->nowUsVal += us;
	}

	static bool dmub(void *c, const uint32_t dw[16]) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		s->dmubHeaders.push_back(dw[0]);
		std::array<uint32_t, 16> copy {};
		for (size_t i = 0u; i < 16u; ++i) copy[i] = dw[i];
		s->dmubCmds.push_back(copy);
		if (s->failDmubOnCall != 0u && s->dmubCmds.size() == s->failDmubOnCall) {
			return false;
		}
		return true;
	}

	static bool scdc_rd(void *c, uint32_t, uint8_t regOff, uint8_t *dst, uint32_t len) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		for (uint32_t i = 0u; i < len; ++i) {
			const uint8_t addr = static_cast<uint8_t>(regOff + i);
			if (addr == rdna4hdmi::kScdcStatusFlags0) {
				dst[i] = s->fltReady ? rdna4hdmi::kScdcStatFltReady : 0u;
			} else if (addr == rdna4hdmi::kScdcUpdateFlags0) {
				if (s->frlStepCursor < s->frlScript.size()) {
					dst[i] = rdna4hdmi::kScdcUpdFltUpdate;
				} else if (s->frlStartAck && s->scdc[rdna4hdmi::kScdcConfig1] != 0u) {
					dst[i] = rdna4hdmi::kScdcUpdFrlStart;
				} else {
					dst[i] = 0u;
				}
			} else if (addr == rdna4hdmi::kScdcStatusFlags1 && s->frlStepCursor < s->frlScript.size()) {
				dst[i] = s->frlScript[s->frlStepCursor].ltp01;
			} else if (addr == rdna4hdmi::kScdcStatusFlags2 && s->frlStepCursor < s->frlScript.size()) {
				dst[i] = s->frlScript[s->frlStepCursor].ltp23;
			} else {
				auto it = s->scdc.find(addr);
				dst[i] = (it != s->scdc.end()) ? it->second : 0u;
			}
		}
		return true;
	}

	static bool scdc_wr(void *c, uint32_t, uint8_t regOff, const uint8_t *src, uint32_t len) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		for (uint32_t i = 0u; i < len; ++i) {
			const uint8_t addr = static_cast<uint8_t>(regOff + i);
			if (addr == rdna4hdmi::kScdcUpdateFlags0 && (src[i] & rdna4hdmi::kScdcUpdFltUpdate) != 0u) {
				if (s->frlStepCursor < s->frlScript.size()) ++s->frlStepCursor;
			} else {
				s->scdc[addr] = src[i];
			}
		}
		return true;
	}

	static bool frl_phy(void *c, uint32_t action, uint8_t rateCode, uint8_t ffeLevel, const uint8_t[4]) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		s->lastPhyAction = static_cast<uint8_t>(action);
		s->lastPhyRate = rateCode;
		s->lastPhyFfe = ffeLevel;
		return true;
	}

	static bool raise_clks(void *c, uint32_t dispKhz, uint32_t dppKhz) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		if (s->raiseClockCalls == 0u && s->writeCount == 0u) {
			s->raiseClocksBeforeAnyWrite = true;
		}
		++s->raiseClockCalls;
		s->lastDispClkKhz = dispKhz;
		s->lastDppClkKhz = dppKhz;
		return !s->failRaiseClocks;
	}

	rdna4hdmi::HdmiHw iface() {
		return { this, rd, wr, now, delay, dmub, scdc_rd, scdc_wr, frl_phy, raise_clks };
	}

	void extract_vpg_slot(uint32_t slot, uint8_t out[36]) const {
		for (uint32_t dw = 0u; dw < 9u; ++dw) {
			const uint32_t w = vpgSlots[slot][dw];
			out[dw * 4u + 0u] = static_cast<uint8_t>(w & 0xFFu);
			out[dw * 4u + 1u] = static_cast<uint8_t>((w >> 8) & 0xFFu);
			out[dw * 4u + 2u] = static_cast<uint8_t>((w >> 16) & 0xFFu);
			out[dw * 4u + 3u] = static_cast<uint8_t>((w >> 24) & 0xFFu);
		}
	}
};

void test_hdmi_rate_selector_all_modes() {
	using namespace rdna4hdmi;

	expect(!hdmi_frl_boot_enabled(false, 0u), "garnet-hdmi-frl default OFF");
	expect(hdmi_frl_boot_enabled(true, 1u), "garnet-hdmi-frl=1 enables FRL");

	// Verify all 6 FRL rate specs strictly monotonic and non-zero
	uint64_t prevEff = 0ULL;
	for (uint8_t c = 1u; c <= 6u; ++c) {
		const auto sp = frl_rate_spec(frl_rate_from_code(c));
		expect(sp.rawKbps > 0ULL && sp.effectivePayloadKbps > prevEff, "FRL rate table monotonic");
		prevEff = sp.effectivePayloadKbps;
	}

	const auto caps21 = make_hdmi21_caps(6u, 600000u);
	const auto scdcOk = make_scdc_ok();

	// 1. 1080p60 8bpc SDR -> HDMI TMDS <= 340 MHz, no scrambling
	const auto t1080p60 = make_timing(1920u, 1080u, 280u, 45u, 148500000ULL);
	const auto p1080 = plan_hdmi_mode(t1080p60, caps21, scdcOk, 8u, false, true);
	expect(p1080.status == HdmiPlanStatus::Ok && p1080.transport == HdmiTransport::HdmiTmds &&
	       !p1080.scrambling && p1080.scdcTmdsConfig == 0x00u,
	       "1080p60 8bpc SDR selects TMDS without scrambling");

	// 2. 4K60 8bpc SDR (594 MHz) -> HDMI 2.0 TMDS > 340 MHz with SCDC scrambling + 1/40 ratio
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto p4k60Sdr = plan_hdmi_mode(t4k60, caps21, scdcOk, 8u, false, false);
	expect(p4k60Sdr.status == HdmiPlanStatus::Ok && p4k60Sdr.transport == HdmiTransport::HdmiTmds &&
	       p4k60Sdr.scrambling && p4k60Sdr.clockRatio1to40 && p4k60Sdr.scdcTmdsConfig == 0x03u,
	       "4K60 8bpc SDR selects HDMI 2.0 TMDS with SCDC scrambling & 1/40 ratio");

	// Without readable SCDC, >340 MHz TMDS fails closed
	rdna4hdmiauto::ScdcProbe noScdc {};
	noScdc.attempted = true;
	noScdc.readable = false;
	const auto p4k60NoScdc = plan_hdmi_mode(t4k60, caps21, noScdc, 8u, false, false);
	expect(p4k60NoScdc.status == HdmiPlanStatus::ScdcRequiredMissing,
	       "4K60 TMDS >340 MHz refused without readable SCDC");

	// 3. 4K60 10bpc HDR10 (742.5 MHz char rate > 600 MHz TMDS) -> FRL 4x6G
	const auto p4k60Hdr = plan_hdmi_mode(t4k60, caps21, scdcOk, 10u, true, true);
	expect(p4k60Hdr.status == HdmiPlanStatus::Ok && p4k60Hdr.transport == HdmiTransport::HdmiFrl &&
	       p4k60Hdr.frlRate == FrlRate::R4x6 && p4k60Hdr.hdr10,
	       "4K60 10bpc HDR10 selects FRL 4x6G");
	expect(plan_hdmi_mode(t4k60, caps21, scdcOk, 10u, true, false).status == HdmiPlanStatus::FrlDisabled,
	       "4K60 10bpc HDR10 fails closed when FRL disabled");

	// 4. 4K120 8bpc SDR (1188 MHz) -> FRL 4x10G; 4K120 10bpc HDR10 -> FRL 4x12G
	const auto t4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
	const auto p4k120Sdr = plan_hdmi_mode(t4k120, caps21, scdcOk, 8u, false, true);
	const auto p4k120Hdr = plan_hdmi_mode(t4k120, caps21, scdcOk, 10u, true, true);
	expect(p4k120Sdr.status == HdmiPlanStatus::Ok && p4k120Sdr.frlRate == FrlRate::R4x10,
	       "4K120 8bpc SDR selects FRL 4x10G");
	expect(p4k120Hdr.status == HdmiPlanStatus::Ok && p4k120Hdr.frlRate == FrlRate::R4x12,
	       "4K120 10bpc HDR10 selects FRL 4x12G");

	// 5. 4K144 CVT-RB2 (~1285 MHz): 8bpc SDR -> 4x10G, 10bpc HDR10 -> 4x12G
	const auto t4k144 = make_timing(3840u, 2160u, 80u, 112u, 1285000000ULL);
	expect(plan_hdmi_mode(t4k144, caps21, scdcOk, 8u, false, true).frlRate == FrlRate::R4x10,
	       "4K144 8bpc SDR selects FRL 4x10G");
	expect(plan_hdmi_mode(t4k144, caps21, scdcOk, 10u, true, true).frlRate == FrlRate::R4x12,
	       "4K144 10bpc HDR10 selects FRL 4x12G");

	// 6. 1440p240 CVT-RB2 (~985 MHz): 8bpc SDR -> 4x8G, 10bpc HDR10 -> 4x10G
	const auto t1440p240 = make_timing(2560u, 1440u, 80u, 115u, 985000000ULL);
	expect(plan_hdmi_mode(t1440p240, caps21, scdcOk, 8u, false, true).frlRate == FrlRate::R4x8,
	       "1440p240 8bpc SDR selects FRL 4x8G");
	expect(plan_hdmi_mode(t1440p240, caps21, scdcOk, 10u, true, true).frlRate == FrlRate::R4x10,
	       "1440p240 10bpc HDR10 selects FRL 4x10G");

	// 7. 4K240 10bpc uncompressed (>48 Gbps) fails closed, while 12 bpp DSC fits FRL 4x8G
	const auto t4k240 = make_timing(3840u, 2160u, 80u, 180u, 2200000000ULL);
	expect(plan_hdmi_mode(t4k240, caps21, scdcOk, 10u, true, true).status == HdmiPlanStatus::ExceedsLinkBandwidth,
	       "4K240 10bpc uncompressed exceeds 4x12G FRL");
	const auto p4k240Dsc = plan_hdmi_mode(t4k240, caps21, scdcOk, 10u, true, true, 192u);
	expect(p4k240Dsc.status == HdmiPlanStatus::Ok && p4k240Dsc.frlRate == FrlRate::R4x8 && p4k240Dsc.useDsc,
	       "4K240 10bpc HDR10 with 12bpp DSC selects FRL 4x8G");

	// Sink FRL cap respected (e.g. maxFrlCode=4 -> 4x8G cannot run 4K120 10bpc)
	const auto caps32g = make_hdmi21_caps(4u, 600000u);
	expect(plan_hdmi_mode(t4k120, caps32g, scdcOk, 10u, true, true).status == HdmiPlanStatus::ExceedsLinkBandwidth,
	       "4K120 10bpc rejected on 32G FRL sink");

	// 8. SDR 10->8 bpc TMDS fallback when 10-bpc exceeds TMDS/SCDC ceiling (HDR10 stays strictly fail-closed)
	const auto p4k60Sdr10Fb = plan_hdmi_mode_with_sdr_fallback(t4k60, caps21, scdcOk, 10u, false, false);
	expect(p4k60Sdr10Fb.status == HdmiPlanStatus::Ok &&
	       p4k60Sdr10Fb.transport == HdmiTransport::HdmiTmds &&
	       p4k60Sdr10Fb.bpc == 8u && !p4k60Sdr10Fb.hdr10 &&
	       p4k60Sdr10Fb.scrambling && p4k60Sdr10Fb.scdcTmdsConfig == 0x03u,
	       "HDMI 2.0 4K60 SDR 10-bpc falls back cleanly to 8-bpc scrambled TMDS when FRL disabled");

	rdna4hdmiauto::HdmiSinkCaps caps14 {};
	caps14.valid = true;
	caps14.isHdmi = true;
	caps14.hasHfVsdb = false;
	caps14.scdcPresent = false;
	caps14.maxTmdsClockKhz = 340000u;
	caps14.maxFrlRateCode = 0u;
	const auto t4k30 = make_timing(3840u, 2160u, 560u, 90u, 297000000ULL);
	const auto p4k30Sdr10Fb = plan_hdmi_mode_with_sdr_fallback(t4k30, caps14, noScdc, 10u, false, false);
	expect(p4k30Sdr10Fb.status == HdmiPlanStatus::Ok &&
	       p4k30Sdr10Fb.transport == HdmiTransport::HdmiTmds &&
	       p4k30Sdr10Fb.bpc == 8u && !p4k30Sdr10Fb.scrambling &&
	       p4k30Sdr10Fb.scdcTmdsConfig == 0x00u,
	       "HDMI 1.4 4K30 SDR 10-bpc falls back cleanly to 8-bpc TMDS");

	// HDMI 2.0 4K30 without readable SCDC (371.25 MHz 10-bpc > 340 MHz) falls back to 297 MHz 8-bpc TMDS
	const auto p4k30NoScdcFb = plan_hdmi_mode_with_sdr_fallback(t4k30, caps21, noScdc, 10u, false, false);
	expect(p4k30NoScdcFb.status == HdmiPlanStatus::Ok && p4k30NoScdcFb.bpc == 8u && !p4k30NoScdcFb.scrambling,
	       "HDMI 2.0 4K30 SDR 10-bpc without SCDC falls back to 8-bpc TMDS");

	// Lower-clock SDR 10-bpc mode that fits within TMDS stays at 10-bpc (no unnecessary fallback)
	const auto p1080Sdr10 = plan_hdmi_mode_with_sdr_fallback(t1080p60, caps21, scdcOk, 10u, false, false);
	expect(p1080Sdr10.status == HdmiPlanStatus::Ok && p1080Sdr10.transport == HdmiTransport::HdmiTmds &&
	       p1080Sdr10.bpc == 10u,
	       "1080p60 SDR 10-bpc stays at 10-bpc TMDS without falling back");

	// HDR10 must NEVER fall back to 8-bpc when FRL is disabled
	const auto p4k60HdrNoFb = plan_hdmi_mode_with_sdr_fallback(t4k60, caps21, scdcOk, 10u, true, false);
	expect(p4k60HdrNoFb.status == HdmiPlanStatus::FrlDisabled,
	       "4K60 HDR10 10-bpc remains strictly fail-closed when FRL disabled");

	// Mode exceeding even 8-bpc TMDS (4K120 @ 1188 MHz) still rejects when FRL disabled
	const auto p4k120NoFb = plan_hdmi_mode_with_sdr_fallback(t4k120, caps21, scdcOk, 10u, false, false);
	expect(p4k120NoFb.status == HdmiPlanStatus::FrlDisabled,
	       "4K120 SDR still fails closed when even 8-bpc exceeds TMDS ceiling");
}

void test_cta_infoframe_packers() {
	using namespace rdna4hdmi;

	// SDR AVI InfoFrame (v2)
	AviInfoParams sdrAvi {};
	sdrAvi.encoding = HdmiPixelEncoding::Rgb444;
	sdrAvi.colorimetry = HdmiColorimetry::DefaultSrgb;
	sdrAvi.quantRange = HdmiQuantRange::Full;
	sdrAvi.vic = 16u; // 1080p60
	uint8_t aviPkt[36] {};
	pack_hdmi_avi_infoframe(sdrAvi, aviPkt);
	expect(aviPkt[0] == 0x82u && aviPkt[1] == 0x02u && aviPkt[2] == 0x0Du, "SDR AVI header v2 len 13");
	expect(aviPkt[4u + 4u] == 16u, "SDR AVI VIC == 16");
	expect(verify_cta_infoframe_checksum(aviPkt), "SDR AVI CTA-861 checksum valid");

	// HDR10 BT.2020 AVI InfoFrame (v3)
	AviInfoParams hdrAvi {};
	hdrAvi.encoding = HdmiPixelEncoding::Rgb444;
	hdrAvi.colorimetry = HdmiColorimetry::Bt2020Rgb;
	hdrAvi.quantRange = HdmiQuantRange::Full;
	hdrAvi.vic = 97u; // 2160p60
	pack_hdmi_avi_infoframe(hdrAvi, aviPkt);
	expect(aviPkt[0] == 0x82u && aviPkt[1] == 0x03u, "BT.2020 AVI uses v3");
	expect(((aviPkt[4u + 2u] >> 6) & 3u) == 3u && ((aviPkt[4u + 3u] >> 4) & 7u) == 6u,
	       "BT.2020 AVI sets C=3 and EC=6");
	expect(verify_cta_infoframe_checksum(aviPkt), "BT.2020 AVI CTA-861 checksum valid");

	// HDR10 Static Metadata InfoFrame (CTA-861-G)
	const auto meta = rdna4modeset::defaultBt2020HdrMeta(1000u, 50u, 1000u, 400u);
	uint8_t hdrPkt[36] {};
	pack_hdmi_hdr_infoframe(meta, hdrPkt);
	expect(hdrPkt[0] == 0x87u && hdrPkt[1] == 0x01u && hdrPkt[2] == 0x1Au, "HDR SMD header 0x87 v1 len 26");
	expect(hdrPkt[4u + 1u] == 2u && hdrPkt[4u + 2u] == 0u, "HDR SMD EOTF=PQ(2), descriptor=Type1(0)");
	expect(verify_cta_infoframe_checksum(hdrPkt), "HDR SMD CTA-861 checksum valid");
}

void test_frl_training_state_machine() {
	using namespace rdna4hdmi;

	// 1. Multi-step training: pattern req -> FFE bump -> all lanes pass -> FRL_START
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0x55u, 0x55u }, // LTP5 on all 4 lanes
			{ 0xEEu, 0xEEu }, // FFE bump
			{ 0x00u, 0x00u }, // Pass
		};
		const auto r = train_hdmi_frl_link(hw.iface(), 3u, FrlRate::R4x12, FrlRate::R4x10);
		expect(r.status == FrlTrainStatus::Ok && r.trainedRate == FrlRate::R4x12 && r.ffeLevel == 1u,
		       "FRL training passes with LTP + FFE bump");
		expect((hw.scdc[kScdcConfig1] & 0x0Fu) == 6u, "SCDC CONFIG1 programmed to 4x12G");
	}

	// 2. Rate drop from 4x12G -> 4x10G allowed when minRequiredRate == 4x10G
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0xFFu, 0xFFu }, // Request rate drop
			{ 0x00u, 0x00u }, // Pass at 4x10G
		};
		const auto r = train_hdmi_frl_link(hw.iface(), 3u, FrlRate::R4x12, FrlRate::R4x10);
		expect(r.status == FrlTrainStatus::Ok && r.trainedRate == FrlRate::R4x10 && r.rateDrops == 1u,
		       "FRL training succeeds after 1 rate drop 4x12G -> 4x10G");
	}

	// 3. Rate drop below minRequiredRate fails closed and clears SCDC CONFIG1
	{
		FakeHdmiHw hw {};
		hw.frlScript = { { 0xFFu, 0xFFu } };
		const auto r = train_hdmi_frl_link(hw.iface(), 3u, FrlRate::R4x10, FrlRate::R4x10);
		expect(r.status == FrlTrainStatus::RateDropBelowMin, "FRL drop below min fails closed");
		expect(hw.scdc[kScdcConfig1] == 0u && hw.lastPhyAction == 0u, "failed FRL clears CONFIG1 and disables PHY");
	}

	// 4. FLT_READY timeout fails closed
	{
		FakeHdmiHw hw {};
		hw.fltReady = false;
		const auto r = train_hdmi_frl_link(hw.iface(), 3u, FrlRate::R4x8, FrlRate::R4x8);
		expect(r.status == FrlTrainStatus::FltReadyTimeout, "FLT_READY timeout fails closed");
	}
}

void test_runtime_refresh_switching_and_rollback() {
	using namespace rdna4hdmi;

	const auto caps21 = make_hdmi21_caps(6u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const HdmiRoute route { 2u, 3u, 3u, 3u, 3u, 3u };

	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto t1080p120 = make_timing(1920u, 1080u, 280u, 45u, 297000000ULL);
	const auto t4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
	const auto t4k144 = make_timing(3840u, 2160u, 80u, 112u, 1285000000ULL);

	HdmiPriorLink prior4k60 {};
	prior4k60.transport = HdmiTransport::HdmiTmds;
	prior4k60.pixelClockKhz = 594000u;
	prior4k60.bpc = 8u;
	prior4k60.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
	prior4k60.scdcPresent = true;

	// 1. TMDS 4K60 (>340 MHz scrambling) -> TMDS 1080p120 (<=340 MHz no scrambling)
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL; // 120 Hz
		const auto plan = plan_hdmi_mode(t1080p120, caps21, scdcOk, 8u, false, true);
		AviInfoParams avi {};
		avi.vic = 63u; // 1080p120
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack, "4K60 TMDS -> 1080p120 TMDS ok");
		expect(!hw.sawHazard && !hw.sawDisallowed, "TMDS switch respects allowlist and avoids 0x52ef");
		expect(hw.scdc[kScdcTmdsConfig] == 0x00u, "SCDC scrambling cleared for 297 MHz TMDS");
		expect(res.aviUploaded && !res.hdrInfoUploaded, "AVI uploaded, HDR InfoFrame not enabled for SDR");
		expect(res.measuredMilliHz >= 115000u && res.measuredMilliHz <= 125000u, "measured rate ~120 Hz");
		uint8_t aviBytes[36] {};
		hw.extract_vpg_slot(kVpgSlotAvi, aviBytes);
		expect(verify_cta_infoframe_checksum(aviBytes) && aviBytes[4u + 4u] == 63u, "VPG slot 0 carries 1080p120 AVI");
	}

	// 2. TMDS 4K60 SDR -> FRL 4K120 HDR10 (4x12G + BT.2020 AVI + PQ HDR10 SMD)
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL; // 120 Hz
		hw.frlScript = { { 0x00u, 0x00u } };
		const auto plan = plan_hdmi_mode(t4k120, caps21, scdcOk, 10u, true, true);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		avi.vic = 118u; // 4K120
		const auto hdrMeta = rdna4modeset::defaultBt2020HdrMeta(1000u, 50u, 1000u, 400u);
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k120, plan, prior4k60, avi, &hdrMeta);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack, "4K60 TMDS -> 4K120 HDR10 FRL ok");
		expect(res.activeTransport == HdmiTransport::HdmiFrl && res.trainedFrlRate == FrlRate::R4x12,
		       "trained at FRL 4x12G");
		expect(res.aviUploaded && res.hdrInfoUploaded, "both AVI and HDR10 SMD InfoFrames uploaded");
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		const uint32_t gen0 = hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db];
		expect((gen0 & (kHdmiGen0SendBit | kHdmiGen3SendBit)) == (kHdmiGen0SendBit | kHdmiGen3SendBit),
		       "HDMI_GENERIC_PACKET_CONTROL0 enables both AVI (slot 0) and HDR10 (slot 3)");
		uint8_t hdrBytes[36] {};
		hw.extract_vpg_slot(kVpgSlotHdrSmd, hdrBytes);
		expect(verify_cta_infoframe_checksum(hdrBytes) && hdrBytes[4u + 1u] == 2u,
		       "VPG slot 3 carries valid PQ HDR10 Static Metadata InfoFrame");
	}

	// 3. Rollback on FRL link training failure (4K60 SDR TMDS -> 4K144 HDR10 FRL fails -> restores 4K60 TMDS)
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.frlScript = { { 0xFFu, 0xFFu } }; // Force rate-drop failure below 4x12G
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		const uint32_t origHTotal = hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob];
		const uint32_t origVTotal = hw.regs[seg2 + rdna4modeset::kSeg2Otg0VTotal + ob];
		const uint32_t origHdmiCtrl = hw.regs[seg2 + kSeg2Dig0HdmiControl + db];
		const uint32_t origGen0 = hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db];

		const auto plan = plan_hdmi_mode(t4k144, caps21, scdcOk, 10u, true, true);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k144, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::FrlTrainFailed && res.rolledBack,
		       "FRL training failure triggers atomic rollback");
		expect(res.activeTransport == HdmiTransport::HdmiTmds, "active transport rolled back to TMDS");
		expect(hw.scdc[kScdcTmdsConfig] == (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
		       "SCDC TMDS_CONFIG restored to 0x03 (>340 MHz scrambling)");
		expect(hw.scdc[kScdcConfig1] == 0u, "SCDC CONFIG1 cleared back to 0");
		expect(hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob] == origHTotal &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VTotal + ob] == origVTotal,
		       "OTG timing restored byte-for-byte");
		expect(hw.regs[seg2 + kSeg2Dig0HdmiControl + db] == origHdmiCtrl &&
		       hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db] == origGen0,
		       "HDMI_CONTROL and InfoFrame control restored");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & 1u) == 1u, "OTG re-enabled after rollback");
		expect((hw.regs[seg2 + kSeg2Dig0HdmiGc + db] & kHdmiGcAvMuteBit) == 0u, "AVMUTE cleared after rollback");
		expect(!hw.sawHazard && !hw.sawDisallowed, "rollback respects allowlist and avoids 0x52ef");
	}

	// 4. Rollback on OPTC underflow after switch
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL;
		hw.forceUnderflow = true;
		const auto plan = plan_hdmi_mode(t1080p120, caps21, scdcOk, 8u, false, true);
		AviInfoParams avi {};
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Underflow && res.rolledBack,
		       "OPTC underflow triggers rollback");
	}

	// 5. decode_hdmi_control_bpc covers 8/10/12/16 bpc and disabled/unreadable values.
	{
		expect(decode_hdmi_control_bpc(0xFFFFFFFFu) == 8u, "unreadable HDMI_CONTROL -> 8 bpc");
		expect(decode_hdmi_control_bpc(kHdmiCtrlPacketGenV1) == 8u, "deep color disabled -> 8 bpc");
		expect(decode_hdmi_control_bpc(kHdmiCtrlDeepColorEnBit | (1u << kHdmiCtrlDeepColorShift)) == 10u,
		       "HDMI_CONTROL deep color code 1 -> 10 bpc");
		expect(decode_hdmi_control_bpc(kHdmiCtrlDeepColorEnBit | (2u << kHdmiCtrlDeepColorShift)) == 12u,
		       "HDMI_CONTROL deep color code 2 -> 12 bpc");
		expect(decode_hdmi_control_bpc(kHdmiCtrlDeepColorEnBit | (3u << kHdmiCtrlDeepColorShift)) == 16u,
		       "HDMI_CONTROL deep color code 3 -> 16 bpc");
	}

	// 6. Null frlPhyOp fails closed on FRL plan BEFORE blanking OTG (zero MMIO writes).
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		auto iface = hw.iface();
		iface.frlPhyOp = nullptr;
		const auto plan = plan_hdmi_mode(t4k120, caps21, scdcOk, 10u, true, true);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		const auto res = switch_hdmi_mode(iface, route, t4k120, plan, prior4k60, avi);
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
		expect(res.status == HdmiSwitchStatus::FrlTrainFailed && !res.rolledBack &&
		       hw.writeCount == 0u && (hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & 1u) == 1u,
		       "null frlPhyOp fails closed before blanking OTG");
	}

	// 7. HDR10 -> SDR switch_hdmi_mode transmits EOTF=0 SDR DRM InfoFrame across >= 2 live frames
	//    before clearing GENERIC3_SEND/CONT.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL; // 120 Hz
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db] =
		    kHdmiGen0SendBit | kHdmiGen0ContBit | kHdmiGen3SendBit | kHdmiGen3ContBit;
		const auto plan = plan_hdmi_mode(t1080p120, caps21, scdcOk, 8u, false, false);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::DefaultSrgb;
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok, "HDR10 -> SDR switch succeeds");
		uint8_t sdrBytes[36] {};
		hw.extract_vpg_slot(kVpgSlotHdrSmd, sdrBytes);
		expect(verify_cta_infoframe_checksum(sdrBytes) && sdrBytes[4u + 1u] == 0u,
		       "VPG slot 3 holds valid SDR EOTF=0 DRM InfoFrame on HDR exit");
		expect(hw.gen0Writes.size() >= 2u &&
		       (hw.gen0Writes[0].val & (kHdmiGen3SendBit | kHdmiGen3ContBit)) ==
		           (kHdmiGen3SendBit | kHdmiGen3ContBit) &&
		       (hw.gen0Writes.back().val & (kHdmiGen3SendBit | kHdmiGen3ContBit)) == 0u &&
		       (hw.gen0Writes.back().frame - hw.gen0Writes[0].frame) >= 2u,
		       "HDR10 exit holds GENERIC3 active for >= 2 live frames to deliver EOTF=0 before clearing");
	}

	// 8. Live-OTG sync_hdmi_hdr10_signaling enter + exit transmits EOTF=0 across >= 2 frames.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL;
		rdna4modeset::Hw mhw {};
		mhw.cookie = &hw;
		mhw.rdSeg = FakeHdmiHw::rd;
		mhw.wrSeg = FakeHdmiHw::wr;
		mhw.nowUs = FakeHdmiHw::now;
		mhw.delayUs = FakeHdmiHw::delay;

		const auto pqMeta = rdna4modeset::defaultBt2020HdrMeta(1000u, 50u, 1000u, 400u);
		expect(sync_hdmi_hdr10_signaling(mhw, route.otg, route.dig, true, pqMeta),
		       "sync_hdmi_hdr10_signaling enter succeeds");
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		expect((hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db] & (kHdmiGen3SendBit | kHdmiGen3ContBit)) ==
		           (kHdmiGen3SendBit | kHdmiGen3ContBit),
		       "HDR10 enter enables GENERIC3_SEND | GENERIC3_CONT");

		hw.gen0Writes.clear();
		expect(sync_hdmi_hdr10_signaling(mhw, route.otg, route.dig, false, pqMeta),
		       "sync_hdmi_hdr10_signaling exit succeeds");
		uint8_t sdrBytes[36] {};
		hw.extract_vpg_slot(kVpgSlotHdrSmd, sdrBytes);
		expect(verify_cta_infoframe_checksum(sdrBytes) && sdrBytes[4u + 1u] == 0u,
		       "live exit uploads valid EOTF=0 DRM InfoFrame");
		expect(hw.gen0Writes.size() == 2u &&
		       (hw.gen0Writes[0].val & (kHdmiGen3SendBit | kHdmiGen3ContBit)) ==
		           (kHdmiGen3SendBit | kHdmiGen3ContBit) &&
		       (hw.gen0Writes[1].val & (kHdmiGen3SendBit | kHdmiGen3ContBit)) == 0u &&
		       (hw.gen0Writes[1].frame - hw.gen0Writes[0].frame) >= 2u,
		       "live HDR10 exit transmits EOTF=0 for >= 2 frames before clearing GENERIC3");
	}
}

void test_cold_start_secondary_hdmi_and_rollback() {
	using namespace rdna4hdmi;

	const auto caps20 = make_hdmi21_caps(0u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const HdmiRoute secRoute { /*otg=*/1u, /*dig=*/2u, /*link=*/2u, /*hpd=*/2u, /*ddcLine=*/2u, /*pllIdx=*/2u };
	const auto plan = plan_hdmi_mode(t4k60, caps20, scdcOk, 8u, false, false);
	expect(plan.status == HdmiPlanStatus::Ok && plan.transport == HdmiTransport::HdmiTmds &&
	       plan.scrambling && plan.clockRatio1to40,
	       "cold-start 4K60 HDMI plans TMDS with SCDC scrambling + 1/40 clock ratio");

	HdmiPriorLink coldPrior {};
	coldPrior.transport = HdmiTransport::None;
	coldPrior.pixelClockKhz = 0u;
	coldPrior.bpc = 8u;
	coldPrior.scdcPresent = true;

	AviInfoParams avi {};
	avi.encoding = HdmiPixelEncoding::Rgb444;
	avi.colorimetry = HdmiColorimetry::Bt709;
	avi.quantRange = HdmiQuantRange::Full;

	const uint32_t seg1 = dcn41_allow_expected_segs[1];
	const uint32_t seg2 = dcn41_allow_expected_segs[2];
	const uint32_t ob = secRoute.otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t odmB = secRoute.otg * rdna4modeset::kSeg2OdmStride;
	const uint32_t db = secRoute.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t be = secRoute.link * rdna4modeset::kSeg2DigStride;
	const uint32_t oppReg = rdna4hdmiauto::kSeg2OppPipe0Control +
	                        secRoute.otg * rdna4hdmiauto::kSeg2OppPipeStride;

	auto seedPrimaryAndColdSecondary = [&](FakeHdmiHw &hw) {
		hw.otgIdx = secRoute.otg;
		hw.digIdx = secRoute.dig;
		hw.strictColdStartHw = true;
		hw.injectConcurrentIpReqBit = true;
		hw.activeFramePeriodUs = 16667ULL; // 60 Hz
		// Primary OTG0 / DIG0 / LINK0 live state
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] = 0x00010201u;
		hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] = rdna4hdmiauto::dccg_gate_disable3_mask(0u);
		hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] = 1u;
		hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + 0u] = 0x00000011u;
		// Cold secondary OTG1 power-gated, unlit, clocks off
		hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + secRoute.otg * 2u] = 0x80000000u;
		hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgConfig + secRoute.otg * 2u] = (1u << 8);
		hw.regs[seg2 + rdna4modeset::kSeg2DcIpReqCntl] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + secRoute.otg] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob] = 0u;
		hw.regs[seg2 + oppReg] = 0u;
	};

	// 1. Happy cold-start secondary 4K60 HDMI bringup alongside live primary OTG0.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw);
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack &&
		       res.activeTransport == HdmiTransport::HdmiTmds,
		       "cold-start secondary HDMI succeeds on unlit power-gated OTG1");
		expect(!hw.sawHazard && !hw.sawDisallowed, "cold-start HDMI respects allowlist and hazard guard");
		expect(hw.raiseClockCalls == 1u && hw.raiseClocksBeforeAnyWrite &&
		       hw.lastDispClkKhz >= 623700u && hw.lastDppClkKhz >= 611820u,
		       "cold-start HDMI raises DISPCLK/DPPCLK before any MMIO write");
		expect(((hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + secRoute.otg * 2u] >> 30) & 3u) == 0u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2DcIpReqCntl] == (1u << 4),
		       "cold-start ungates DOMAIN1_PG and preserves concurrent DC_IP_REQUEST_CNTL bits via RMW");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + secRoute.otg] & (1u << 31)) != 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & 0x10001u) == 0x10001u,
		       "cold-start sets VTG_ENABLE bit 31 and enables OTG1 master state");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeEnCntl + be] & 1u) == 1u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeClkCntl + be] & 0x10u) == 0x10u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeCntl + be] & 0x70000007u) ==
		           ((secRoute.hpd << 28) | rdna4dpms::kDigModeHdmiTmds) &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeCntl + be] & (1u << (8u + secRoute.dig))) != 0u &&
		       (hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + secRoute.link] & 1u) == 1u,
		       "cold-start enables DIG BE clocks/enable/mode/HPD/FE-route and SYMCLK link");
		expect((hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] &
		        rdna4hdmiauto::dccg_gate_disable3_mask(secRoute.otg)) ==
		           rdna4hdmiauto::dccg_gate_disable3_mask(secRoute.otg) &&
		       (hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] & (1u << secRoute.otg)) != 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB] & 7u) == 7u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob] & 0x103u) == 0x103u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB] == (0xFFF00000u | (secRoute.otg << 16)) &&
		       (hw.regs[seg2 + oppReg] & 1u) == 1u,
		       "cold-start enables DCCG3/5, OPTC/OTG clocks, OPTC_DATA_SOURCE_SELECT, and OPP pipe");
		expect(hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] == 0x00010201u &&
		       (hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] &
		        rdna4hdmiauto::dccg_gate_disable3_mask(0u)) == rdna4hdmiauto::dccg_gate_disable3_mask(0u) &&
		       (hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] & 1u) == 1u &&
		       hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + 0u] == 0x00000011u,
		       "cold-start secondary HDMI preserves primary OTG0/DCCG0/SYMCLK0 bits");
	}

	// 2. Cold-start rollback on OTG enable timeout disables PHY & secondary clocks without touching primary.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw);
		hw.failOtgEnable = true;
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::OtgEnableTimeout && res.rolledBack &&
		       res.activeTransport == HdmiTransport::None,
		       "cold-start OTG enable timeout rolls back to HdmiTransport::None");
		// Last DMUB command must be TRANSMITTER_CONTROL DISABLE (phyId in byte 0, action=0 in byte 1), not ENABLE.
		const bool lastIsXmitDisable = !hw.dmubCmds.empty() &&
		                               hw.dmubCmds.back()[0] == rdna4dpms::kDmubHdrXmit &&
		                               (hw.dmubCmds.back()[1] & 0xFFu) == secRoute.link &&
		                               ((hw.dmubCmds.back()[1] >> 8) & 0xFFu) == rdna4dpms::kAtomXmitDisable;
		expect(lastIsXmitDisable, "cold-start rollback submits DMUB transmitter DISABLE instead of re-enabling PHY");
		expect(hw.scdc[kScdcTmdsConfig] == 0u, "cold-start rollback clears SCDC TMDS scrambling");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + secRoute.otg] & (1u << 31)) == 0u &&
		       (hw.regs[seg2 + oppReg] & 1u) == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob] & 3u) == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB] & 3u) == 0u &&
		       (hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] &
		        rdna4hdmiauto::dccg_gate_disable3_mask(secRoute.otg)) == 0u &&
		       (hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] & (1u << secRoute.otg)) == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeEnCntl + be] & 1u) == 0u &&
		       (hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + secRoute.link] & 1u) == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] & 1u) == 0u,
		       "cold-start rollback turns off secondary VTG/OPP/OTG/OPTC/DCCG/DIG-BE/SYMCLK/FIFO");
		expect(hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] == 0x00010201u &&
		       hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] == rdna4hdmiauto::dccg_gate_disable3_mask(0u) &&
		       hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] == 1u &&
		       hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + 0u] == 0x00000011u,
		       "cold-start rollback preserves primary OTG0/DCCG0/SYMCLK0 intact");
	}

	// 3. Cold-start raiseClocks failure fails closed with zero MMIO writes.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw);
		hw.failRaiseClocks = true;
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::ClockDmubFailed &&
		       res.failSubstage == HdmiFailSubstage::RaiseClocks &&
		       !res.rolledBack &&
		       hw.writeCount == 0u && hw.dmubHeaders.empty(),
		       "cold-start raiseClocks failure fails closed with RaiseClocks substage before MMIO/DMUB");
	}

	// 4. Cold-start TMDS DMUB failure reports exact substage and rolls back cleanly.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw);
		hw.failDmubOnCall = 2u; // fail encoder_control after set_pixel_clock
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::ClockDmubFailed &&
		       res.failSubstage == HdmiFailSubstage::TmdsEncDmub &&
		       res.rolledBack && res.activeTransport == HdmiTransport::None,
		       "cold-start TMDS DMUB failure reports TmdsEncDmub substage and rolls back");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeEnCntl + be] & 1u) == 0u &&
		       (hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + secRoute.link] & 1u) == 0u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] == 0x00010201u,
		       "cold-start TMDS DMUB rollback cleans DIG BE/SYMCLK and preserves primary OTG0");
	}
}

void test_dprefclk_720mhz_and_cross_mapped_fmt() {
	using namespace rdna4hdmi;

	const auto caps21 = make_hdmi21_caps(6u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const HdmiRoute route { 2u, 3u, 3u, 3u, 3u, 3u };
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	// >1.6 GHz pixel clock (2200 MHz 4K240 DSC): fails dtoInt > 15 under hardcoded 100 MHz,
	// succeeds cleanly under unified 720 MHz DPREFCLK (explicit or default when dpRefClkHz == 0).
	const auto t4k240 = make_timing(3840u, 2160u, 80u, 180u, 2200000000ULL);

	HdmiPriorLink prior4k60 {};
	prior4k60.transport = HdmiTransport::HdmiTmds;
	prior4k60.pixelClockKhz = 594000u;
	prior4k60.bpc = 8u;
	prior4k60.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
	prior4k60.scdcPresent = true;

	// Confirm 2.2 GHz fails dtoInt > 15 under legacy 100 MHz refclk, proving unified 720 MHz is active.
	{
		rdna4modeset::TimingRegs trBad {}, trGood {};
		expect(!rdna4modeset::computeTimingRegs(t4k240, 100000000u, 680u, 300u, &trBad),
		       "2.2 GHz timing exceeds dtoInt<=15 under hardcoded 100 MHz refclk");
		expect(rdna4modeset::computeTimingRegs(t4k240, 720000000u, 680u, 300u, &trGood),
		       "2.2 GHz timing fits dtoInt<=15 under unified 720 MHz DPREFCLK");
	}

	for (uint32_t refHz : { 720000000u, 0u }) {
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 4167ULL; // 240 Hz
		hw.frlScript = { { 0x00u, 0x00u } };
		auto h = hw.iface();
		h.dpRefClkHz = refHz;
		const auto plan = plan_hdmi_mode(t4k240, caps21, scdcOk, 10u, true, true, 192u);
		expect(plan.status == HdmiPlanStatus::Ok && plan.useDsc, "4K240 DSC plan ok");
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		const auto res = switch_hdmi_mode(h, route, t4k240, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack,
		       "HDMI switch >1.6 GHz succeeds with unified 720 MHz DPREFCLK");
	}

	// Cross-mapped OPTC_DATA_SOURCE_SELECT: OTG2 fed by pipe 1 (0xFFF10000).
	// 10-bpc HDMI switch must program FMT1_BIT_DEPTH_CONTROL (leaving FMT2 untouched)
	// and roll back FMT1 cleanly on underflow.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t odmB = route.otg * rdna4modeset::kSeg2OdmStride;
		const uint32_t fmt1 = seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + 1u * rdna4modeset::kSeg2FmtStride;
		const uint32_t fmt2 = seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + 2u * rdna4modeset::kSeg2FmtStride;
		hw.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB] = 0xFFF10000u;
		hw.regs[fmt1] = 0x00000000u;
		hw.regs[fmt2] = 0xCAFE1234u; // sentinel on unmapped OTG-index FMT2
		hw.activeFramePeriodUs = 8333ULL;
		hw.frlScript = { { 0x00u, 0x00u } };
		const auto t4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
		const auto plan = plan_hdmi_mode(t4k120, caps21, scdcOk, 10u, true, true);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;

		const auto ok = switch_hdmi_mode(hw.iface(), route, t4k120, plan, prior4k60, avi);
		expect(ok.status == HdmiSwitchStatus::Ok && !ok.rolledBack,
		       "cross-mapped OTG2<-pipe1 HDMI 10bpc switch succeeds");
		expect(hw.regs[fmt1] == rdna4modeset::fmtBitDepthControl(10u) && hw.regs[fmt2] == 0xCAFE1234u,
		       "cross-mapped HDMI switch programs resolved FMT1 and leaves FMT2 untouched");

		// Rollback on underflow restores FMT1 to its pre-switch value (10-bpc) and still leaves FMT2 untouched.
		hw.activeFramePeriodUs = 16667ULL; // match 60 Hz t4k60 target so verification reaches underflow check
		hw.forceUnderflow = true;
		const auto plan8 = plan_hdmi_mode(t4k60, caps21, scdcOk, 8u, false, true);
		const auto fail = switch_hdmi_mode(hw.iface(), route, t4k60, plan8, prior4k60, avi);
		expect(fail.status == HdmiSwitchStatus::Underflow && fail.rolledBack,
		       "cross-mapped HDMI underflow triggers rollback");
		expect(hw.regs[fmt1] == rdna4modeset::fmtBitDepthControl(10u) && hw.regs[fmt2] == 0xCAFE1234u,
		       "cross-mapped HDMI rollback restores FMT1 and preserves FMT2");
	}
}

} // namespace

int main() {
	test_hdmi_rate_selector_all_modes();
	test_cta_infoframe_packers();
	test_frl_training_state_machine();
	test_runtime_refresh_switching_and_rollback();
	test_cold_start_secondary_hdmi_and_rollback();
	test_dprefclk_720mhz_and_cross_mapped_fmt();
	std::printf("dcn_hdmi_modeset_test: %d checks, %d failed\n", gChecks, gFailed);
	return gFailed ? 1 : 0;
}
