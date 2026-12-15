// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// End-to-end simulated multi-display integration test on a stateful 4-pipe
// DCN 4.01 MMIO register bank. Chains real production modules together:
//   - DML 2.1 multi-stream solver (dcn41_dml21_bridge.h)
//   - 1..4-head pipe/ODM/MST allocator (dcn_odm_mst_pure.h)
//   - Live CRB/DET programmer (dcn41_det_pure.h)
//   - Secondary plane bringup / A-B flip / drained rollback (dcn_secondary_plane_pure.h)
//   - Automatic DP+HDMI dual-display HPD/DPMS/S3 state machine (dcn41_hdmi_auto_pure.h)
// Asserts DCN41 allowlist compliance, zero 0x52ef hazard reads/writes,
// live CRB sum <= 21 at every MMIO write, and Primary OTG0 non-interference.
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dml21_bridge.h"
#include "dcn/dcn41_hdmi_auto_pure.h"
#include "dcn/dcn41_multihead_dml.h"
#include "dcn/dcn_odm_mst_pure.h"
#include "dcn/dcn_secondary_plane_pure.h"
#include "dcn41_allow_ranges.h"
#include "dml21-oracle/fixture.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <unordered_map>

namespace {

int gChecks = 0;
int gFailed = 0;

void expect(bool cond, const char *label) {
	++gChecks;
	if (!cond) {
		++gFailed;
		std::fprintf(stderr, "FAIL: %s\n", label);
	}
}

template <size_t Count>
rdna4dml::ClockTable makeClockTable(const uint32_t (&vals)[Count]) {
	rdna4dml::ClockTable t {};
	t.count = static_cast<uint32_t>(Count);
	std::memcpy(t.kHz, vals, sizeof(vals));
	return t;
}

rdna4dml::Soc makeDmlSoc(uint32_t mallMiB, uint32_t dramCh) {
	rdna4dml::Soc s {};
	s.mallMiB = mallMiB;
	s.dramChannels = dramCh;
	s.dramChannelWidthBytes = FIXTURE_DRAM_CHANNEL_WIDTH_BYTES;
	s.dramTransactionsPerClock = FIXTURE_DRAM_TRANSACTIONS_PER_CLOCK;
	s.uclk = makeClockTable(fixture_uclk_khz);
	s.fclk = makeClockTable(fixture_fclk_khz);
	s.dcfclk = makeClockTable(fixture_dcfclk_khz);
	s.dispclk = makeClockTable(fixture_dispclk_khz);
	s.dppclk = makeClockTable(fixture_dppclk_khz);
	s.dtbclk = makeClockTable(fixture_dtbclk_khz);
	s.socclk = makeClockTable(fixture_socclk_khz);
	s.uclkBlackoutNs = FIXTURE_UCLK_BLACKOUT_NS;
	s.fclkBlackoutNs = FIXTURE_FCLK_BLACKOUT_NS;
	s.stutterEnterExitNs = FIXTURE_STUTTER_ENTER_EXIT_NS;
	s.stutterExitNs = FIXTURE_STUTTER_EXIT_NS;
	return s;
}

rdna4dml::Stream makeDmlStream(uint32_t w, uint32_t h, uint32_t hTotal, uint32_t vTotal,
                               uint32_t pclkKhz, rdna4dml::Link link, uint8_t bpc,
                               uint8_t lanes, uint8_t dscSlices = 0u, uint16_t dscBppX16 = 0u) {
	rdna4dml::Stream st {};
	st.hActive = w;
	st.hTotal = hTotal;
	st.hFront = 48u;
	st.hSync = 32u;
	st.vActive = h;
	st.vTotal = vTotal;
	st.vFront = 3u;
	st.vSync = 5u;
	st.pixelKHz = pclkKhz;
	st.pitchPixels = rdna4secplane::aligned_pitch_px(w);
	st.link = link;
	st.bpc = bpc;
	st.lanes = lanes;
	st.dscSlices = dscSlices;
	st.dscBppX16 = dscBppX16;
	st.cursorWidth = 128u;
	return st;
}

rdna4multi::DisplayRequest makeDisplayReq(uint32_t id, uint32_t dig, uint32_t w, uint32_t h,
                                          uint32_t pclkKhz, bool isDp, bool pinned = false,
                                          uint32_t prefOtg = rdna4multi::kPipeNone) {
	rdna4multi::DisplayRequest r {};
	r.active = true;
	r.displayId = id;
	r.dig = dig;
	r.preferredOtg = prefOtg;
	r.pinnedPrimary = pinned;
	r.isDp = isDp;
	r.width = w;
	r.height = h;
	r.hTotal = w + 160u;
	r.vTotal = h + 45u;
	r.pixelClockKhz = pclkKhz;
	r.bpc = 8u;
	return r;
}

// Unified 4-pipe simulated DCN 4.01 MMIO register bank shared across DET,
// secondary plane, ODM, and dual-display state machine helpers.
struct SimDcn41Hw {
	static constexpr uint32_t kSegBases[5] = {
		0x00000012u, 0x000000c0u, 0x000034c0u, 0x00009000u, 0x02403c00u
	};

	std::unordered_map<uint64_t, uint32_t> regs;
	uint32_t deniedWrites { 0u };
	uint32_t hazardTouches { 0u };
	uint32_t maxLiveCrbSum { 0u };
	uint32_t primaryOtgDisables { 0u };
	bool injectFlipStuck { false };
	bool injectOptcUnderflow { false };
	uint32_t failOdmOnWrite { 0u };
	uint32_t odmWriteCount { 0u };

	static uint64_t key(uint32_t seg, uint32_t off) {
		return (static_cast<uint64_t>(seg) << 32) | off;
	}

	static bool allowedWrite(uint32_t seg, uint32_t off) {
		if (seg >= 5u) return false;
		const uint32_t absDw = kSegBases[seg] + off;
		for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
			if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
		}
		for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i) {
			if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
		}
		for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
			if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
		}
		return false;
	}

	static uint32_t detRegVal(uint32_t segs) {
		const uint32_t s = segs & rdna4det::kDetSizeMask;
		return s | (s << rdna4det::kDetCurShift);
	}

	void initSinglePrimaryBoot(uint32_t compSegs = 4u, uint32_t det0Segs = 17u) {
		using namespace rdna4secplane;
		regs.clear();
		deniedWrites = 0u;
		hazardTouches = 0u;
		maxLiveCrbSum = 0u;
		primaryOtgDisables = 0u;
		injectFlipStuck = false;
		injectOptcUnderflow = false;
		failOdmOnWrite = 0u;
		odmWriteCount = 0u;

		regs[key(1u, kSeg1DccgGateDisable6)] = 0x1u;
		regs[key(1u, kSeg1DppClkCtrl)] = 0x1u;
		regs[key(2u, kSeg2DcIpReqCntl)] = 0u;
		regs[key(2u, rdna4det::kSeg2WmUrgA)] = 0x00001234u;
		regs[key(2u, rdna4det::kSeg2CompbufCtrl)] = 0x00040000u | detRegVal(compSegs);
		regs[key(2u, rdna4det::kSeg2Det0Ctrl + 0u)] = detRegVal(det0Segs);
		regs[key(2u, rdna4det::kSeg2Det0Ctrl + 1u)] = 0u;
		regs[key(2u, rdna4det::kSeg2Det0Ctrl + 2u)] = 0u;
		regs[key(2u, rdna4det::kSeg2Det0Ctrl + 3u)] = 0u;

		// Primary OTG0 lit, OTG1..3 dark.
		regs[key(2u, rdna4det::kSeg2Otg0Control + 0u * rdna4det::kSeg2OtgStride)] = rdna4det::kOtgActiveMask;
		for (uint32_t p = 1u; p < rdna4det::kNumPipes; ++p) {
			regs[key(2u, rdna4det::kSeg2Otg0Control + p * rdna4det::kSeg2OtgStride)] = 0u;
		}
		// Primary HUBP0 VM aperture & all 4 pipes initialized cleanly.
		regs[key(2u, kSeg2HubpReq0VmAperLo)] = 0x00800000u;
		regs[key(2u, kSeg2HubpReq0VmAperHi)] = 0x0080ffffu;
		regs[key(2u, kSeg2HubpReq0VmL1Tlb)] = 0x00000010u;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			const uint32_t hb = p * kSeg2HubpStride;
			const uint32_t mb = p * kSeg3MpccStride;
			const uint32_t odmB = p * rdna4det::kSeg2OdmStride;
			regs[key(2u, kSeg2Domain0PgConfig + p * 2u)] = 1u;
			regs[key(2u, kSeg2Domain0PgStatus + p * 2u)] = 0u;
			regs[key(2u, kSeg2Hubp0Cntl + hb)] = (p == 0u) ? 0u : kHubpNoOutstandingReq;
			regs[key(2u, kSeg2Hubp0ClkCntl + hb)] = (p == 0u) ? (kHubpClkEnableMask | kHubpClkStatusMask) : 0u;
			regs[key(2u, kSeg2HubpReq0FlipCtrl + hb)] = 0u;
			regs[key(2u, rdna4det::kSeg2Optc0Global + odmB)] = 0u;
			regs[key(3u, kSeg3Mpcc0Status + mb)] = (p == 0u) ? 0u : kMpccStatusIdleDisVal;
			regs[key(3u, kSeg3MpcOut0Mux + p * kSeg3MpcOutStride)] = (p == 0u) ? 0x4100u : 0x400fu;
		}
		regs[key(2u, rdna4multi::kSeg2Optc0DataSrcSel)] = 0xFFF00000u;
		regs[key(2u, rdna4multi::kSeg2Optc0WidthCtrl)] = 3840u;
		regs[key(2u, rdna4multi::kSeg2Optc0MemCfg)] = 1u;
		regs[key(2u, rdna4multi::kSeg2Otg0HTimingCntl)] = 0u;
		regs[key(2u, rdna4multi::kSeg2Otg0GlobalCtrl2)] = 0u;
		maxLiveCrbSum = liveCrbSum();
	}

	uint32_t liveCrbSum() const {
		uint32_t s = (rdRaw(2u, rdna4det::kSeg2CompbufCtrl) >> rdna4det::kDetCurShift) & rdna4det::kDetSizeMask;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			s += (rdRaw(2u, rdna4det::kSeg2Det0Ctrl + p) & rdna4det::kDetSizeMask);
		}
		return s;
	}

	void setOtgActive(uint32_t otg, bool on) {
		const uint32_t off = rdna4det::kSeg2Otg0Control + otg * rdna4det::kSeg2OtgStride;
		regs[key(2u, off)] = on ? rdna4det::kOtgActiveMask : 0u;
	}

	bool isOtgActive(uint32_t otg) const {
		const uint32_t off = rdna4det::kSeg2Otg0Control + otg * rdna4det::kSeg2OtgStride;
		return (rdRaw(2u, off) & rdna4det::kOtgActiveMask) == rdna4det::kOtgActiveMask;
	}

	uint32_t rdRaw(uint32_t seg, uint32_t off) const {
		auto it = regs.find(key(seg, off));
		return (it != regs.end()) ? it->second : 0u;
	}

	uint32_t rd(uint32_t seg, uint32_t off) {
		if (seg == 2u && off == rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) {
			++hazardTouches;
			return 0xFFFFFFFFu;
		}
		return rdRaw(seg, off);
	}

	bool wr(uint32_t seg, uint32_t off, uint32_t val, bool countOdm = false) {
		using namespace rdna4secplane;
		if (seg == 2u && off == rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) {
			++hazardTouches;
			return false;
		}
		if (!allowedWrite(seg, off)) {
			++deniedWrites;
			return false;
		}
		if (countOdm) {
			++odmWriteCount;
			if (failOdmOnWrite != 0u && odmWriteCount == failOdmOnWrite) return false;
		}

		// CRB / DET registers commit req -> current and track peak live sum.
		if (seg == 2u && (off == rdna4det::kSeg2CompbufCtrl ||
		                  (off >= rdna4det::kSeg2Det0Ctrl && off < rdna4det::kSeg2Det0Ctrl + rdna4det::kNumPipes))) {
			const uint32_t req = val & rdna4det::kDetSizeMask;
			const uint32_t status = (off == rdna4det::kSeg2CompbufCtrl) ? (rdRaw(2u, off) & 0x80040000u) : 0u;
			regs[key(seg, off)] = status | (val & 0x0001001fu) | (req << rdna4det::kDetCurShift);
			const uint32_t sum = liveCrbSum();
			if (sum > maxLiveCrbSum) maxLiveCrbSum = sum;
			return true;
		}

		// OTG master enable/disable tracking (also guards Primary OTG0!).
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			const uint32_t otgOff = rdna4det::kSeg2Otg0Control + p * rdna4det::kSeg2OtgStride;
			if (seg == 2u && off == otgOff) {
				if (p == 0u && (val & 1u) == 0u) ++primaryOtgDisables;
				regs[key(seg, off)] = (val & 1u) ? (val | (1u << 16)) : (val & ~(1u << 16));
				return true;
			}
			const uint32_t lockOff = kSeg2Otg0MasterLock + p * kSeg2OtgStride;
			if (seg == 2u && off == lockOff) {
				regs[key(seg, off)] = (val & 1u) ? (1u | kOtgLockStatusMask) : 0u;
				return true;
			}
			const uint32_t hb = p * kSeg2HubpStride;
			if (seg == 2u && off == kSeg2Hubp0Cntl + hb) {
				uint32_t next = val & ~kHubpUnderflowClear;
				if ((val & kHubpBlankEnMask) != 0u) next |= kHubpNoOutstandingReq | kHubpInBlankMask;
				else next &= ~(kHubpNoOutstandingReq | kHubpInBlankMask);
				regs[key(seg, off)] = next;
				return true;
			}
			if (seg == 2u && off == kSeg2Hubp0ClkCntl + hb) {
				uint32_t next = val & ~kHubpClkStatusMask;
				if ((val & kHubpClkEnableMask) != 0u) next |= kHubpClkStatusMask;
				regs[key(seg, off)] = next;
				return true;
			}
			if (seg == 2u && off == kSeg2HubpReq0PriAddrLo + hb) {
				regs[key(seg, off)] = val;
				const uint32_t hi = rdRaw(2u, kSeg2HubpReq0PriAddrHi + hb);
				regs[key(2u, kSeg2HubpReq0FlipCtrl + hb)] = injectFlipStuck ? kFlipPendingMask : 0u;
				if (!injectFlipStuck) {
					regs[key(2u, kSeg2HubpReq0EarliestLo + hb)] = val;
					regs[key(2u, kSeg2HubpReq0EarliestHi + hb)] = hi;
				}
				return true;
			}
			const uint32_t odmB = p * rdna4det::kSeg2OdmStride;
			if (seg == 2u && off == rdna4det::kSeg2Optc0Global + odmB) {
				uint32_t next = val & ~rdna4det::kOptcWriteClearMask;
				if (p != 0u && injectOptcUnderflow) next |= rdna4det::kOptcUnderflowMask;
				regs[key(seg, off)] = next;
				return true;
			}
			const uint32_t dpgB = p * kSeg2DpgStride;
			if (seg == 2u && off == kSeg2Dpg0Control + dpgB) {
				regs[key(seg, off)] = val;
				regs[key(2u, kSeg2Dpg0Status + dpgB)] = 0u;
				return true;
			}
			const uint32_t mb = p * kSeg3MpccStride;
			if (seg == 3u && off == kSeg3Mpcc0Control + mb) {
				regs[key(seg, off)] = val;
				regs[key(3u, kSeg3Mpcc0Status + mb)] = ((val & 3u) == 0u) ? kMpccStatusIdleDisVal : 0u;
				return true;
			}
		}

		regs[key(seg, off)] = val;
		return true;
	}

	rdna4det::Hw detHw() {
		return rdna4det::Hw {
			this,
			[](void *c, uint32_t off) -> uint32_t { return static_cast<SimDcn41Hw *>(c)->rd(2u, off); },
			[](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<SimDcn41Hw *>(c)->wr(2u, off, val); },
			[](void *, uint32_t) {},
		};
	}

	rdna4secplane::PlaneHw planeHw() {
		return rdna4secplane::PlaneHw {
			this,
			[](void *c, uint32_t seg, uint32_t off) -> uint32_t { return static_cast<SimDcn41Hw *>(c)->rd(seg, off); },
			[](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool { return static_cast<SimDcn41Hw *>(c)->wr(seg, off, val); },
			[](void *, uint32_t) {},
		};
	}

	rdna4multi::OdmHw odmHw() {
		return rdna4multi::OdmHw {
			this,
			[](void *c, uint32_t seg, uint32_t off) -> uint32_t { return static_cast<SimDcn41Hw *>(c)->rd(seg, off); },
			[](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool { return static_cast<SimDcn41Hw *>(c)->wr(seg, off, val, true); },
			[](void *, uint32_t) {},
		};
	}
};

rdna4secplane::BringupConfig makeSecondaryPlaneCfg(uint32_t pipe, uint32_t otg, uint32_t w, uint32_t h,
                                                   uint32_t pclkKhz, uint32_t detSegs) {
	rdna4secplane::BringupConfig cfg {};
	cfg.pipe = pipe;
	cfg.otg = otg;
	cfg.primaryPipe = 0u;
	cfg.width = w;
	cfg.height = h;
	cfg.pitchPx = rdna4secplane::aligned_pitch_px(w);
	cfg.hTotal = w + 160u;
	cfg.vTotal = h + 45u;
	cfg.hBlankStart = w + 80u;
	cfg.hBlankEnd = 80u;
	cfg.vBlankStart = h + 25u;
	cfg.vBlankEnd = 25u;
	cfg.pixelClockKhz = pclkKhz;
	cfg.plannedDetSegs = detSegs;
	const uint64_t frameBytes = static_cast<uint64_t>(cfg.pitchPx) * h * 4ULL;
	const uint64_t alignedFrame = (frameBytes + 0xFFFFFULL) & ~0xFFFFFULL;
	cfg.buffers.vramMcBase = 0x8000000000ULL;
	cfg.buffers.bar0LimitBytes = 16ULL * 1024ULL * 1024ULL * 1024ULL;
	cfg.buffers.primaryMc = 0x8004000000ULL;
	cfg.buffers.primaryBytes = 3840ULL * 2160ULL * 4ULL;
	cfg.buffers.frameBytes = alignedFrame;
	cfg.buffers.mcA = 0x8010000000ULL + static_cast<uint64_t>(pipe) * 0x04000000ULL;
	cfg.buffers.mcB = cfg.buffers.mcA + alignedFrame;
	return cfg;
}

// Scenario 1: End-to-end Dual-Display (DP 4K160 DSC + HDMI 1440p60) across Navi 44 & Navi 48,
// chaining DML 2.1 -> allocate_pipes -> program_multi_pipe_det -> secondary plane bringup/flip ->
// 5x hot-unplug/replug cycles with DET0 reclaim and Primary OTG0 isolation.
void test_sim_dual_display_dml_hpd_cycles() {
	for (int sku = 0; sku < 2; ++sku) {
		const bool isNavi48 = (sku == 1);
		const amdgpu::AsicId asic = isNavi48 ? amdgpu::AsicId::Navi48 : amdgpu::AsicId::Navi44;
		const uint32_t umcCh = isNavi48 ? 32u : 16u;
		const uint32_t mallMiB = isNavi48 ? 64u : 32u;

		// 1. Solve real DML 2.1 for 4K@160Hz DSC DP + 1440p@60Hz HDMI.
		rdna4dml::Input dmlIn {};
		dmlIn.soc = makeDmlSoc(mallMiB, umcCh);
		dmlIn.count = 2u;
		dmlIn.enableFams2 = true;
		dmlIn.enableSubVp = false;
		dmlIn.streams[0] = makeDmlStream(3840u, 2160u, 4000u, 2222u, 1422080u,
		                                 rdna4dml::Link::DpHbr3, 10u, 4u, 4u, 192u);
		dmlIn.streams[1] = makeDmlStream(2560u, 1440u, 2720u, 1481u, 241500u,
		                                 rdna4dml::Link::HdmiTmds, 8u, 0u);
		rdna4dml::Result dmlOut {};
		expect(rdna4dml::solve(dmlIn, dmlOut),
		       isNavi48 ? "Navi48 DML2.1 solves 4K160 DSC DP + 1440p60 HDMI"
		                : "Navi44 DML2.1 solves 4K160 DSC DP + 1440p60 HDMI");

		SimDcn41Hw hw;
		hw.initSinglePrimaryBoot(4u, 17u);

		rdna4hdmiauto::DualDisplayStateMachine sm {};
		sm.init(true);
		rdna4hdmiauto::SecondaryRoute rt {};
		rt.otg = 1u; rt.dig = 3u; rt.link = 3u; rt.pll = 1u;
		rt.hpd = 3u; rt.ddcLine = 3u; rt.isDp = false; rt.fromAtomBios = true;
		rdna4hdmiauto::HdmiNegotiatedMode mode1440 {};
		mode1440.ok = true;
		mode1440.timing.width = 2560u; mode1440.timing.height = 1440u;
		mode1440.pixelClockKhz = 241500u;

		// Verify DML2.1 result bridges cleanly into MultiHeadPlan CRB allocation.
		{
			rdna4multi::AllocatorConfig dmlCfg {};
			dmlCfg.maxDispClkKhz = 2000000u;
			dmlCfg.maxDppClkKhz = 2000000u;
			dmlCfg.allowOdmCombine = false;
			dmlCfg.allowMst = true;
			dmlCfg.compbufSegs = dmlOut.compbufSegments;
			dmlCfg.mall = rdna4multi::query_mall_profile(asic, umcCh);
			rdna4multi::DisplayRequest dmlReqs[4] {};
			dmlReqs[0] = makeDisplayReq(1u, 0u, 3840u, 2160u, 1422080u, true, true, 0u);
			dmlReqs[0].dscEnabled = true; dmlReqs[0].dscSlicesH = 4u; dmlReqs[0].dscBppX16 = 192u;
			dmlReqs[1] = makeDisplayReq(2u, 3u, 2560u, 1440u, 241500u, false, false, 1u);
			expect(rdna4multi::apply_dml21_result(dmlOut, dmlReqs, 2u, &dmlCfg), "apply_dml21_result succeeds");
			const auto dmlPlan = rdna4multi::allocate_pipes(dmlReqs, 2u, dmlCfg);
			expect(dmlPlan.status == rdna4multi::AllocStatus::Ok && dmlPlan.totalPipesUsed == 2u,
			       "DML2.1-backed dual-display pipe plan succeeds");
		}

		for (uint32_t cycle = 0u; cycle < 5u; ++cycle) {
			// Production dcn41_hdmi_auto.cpp path: allocate_pipes guarantees >= 3 DET segs/pipe.
			rdna4multi::AllocatorConfig cfg {};
			cfg.maxDispClkKhz = 2000000u;
			cfg.maxDppClkKhz = 2000000u;
			cfg.allowOdmCombine = false;
			cfg.allowMst = true;
			cfg.compbufSegs = 4u;
			cfg.mall = rdna4multi::query_mall_profile(asic, umcCh);

			rdna4multi::DisplayRequest reqs[4] {};
			reqs[0] = makeDisplayReq(1u, 0u, 3840u, 2160u, 1422080u, true, true, 0u);
			reqs[0].dscEnabled = true; reqs[0].dscSlicesH = 4u; reqs[0].dscBppX16 = 192u;
			reqs[1] = makeDisplayReq(2u, 3u, 2560u, 1440u, 241500u, false, false, 1u);

			const auto plan = rdna4multi::allocate_pipes(reqs, 2u, cfg);
			expect(plan.status == rdna4multi::AllocStatus::Ok && plan.totalPipesUsed == 2u &&
			       plan.heads[0].otg == 0u && plan.heads[1].otg == 1u &&
			       plan.heads[1].detSegsPrimary >= rdna4det::kDisp2DetSegs,
			       "production dual-display pipe allocation succeeds");

			// Step A: HPD plug -> state machine Probing -> shrink DET0 & allocate DET1 BEFORE lighting OTG1.
			if (cycle == 0u) {
				expect(sm.begin_boot_probe(true, true), "cycle 0 boot probe enters Probing");
			} else {
				const auto act = sm.on_hpd_event_for_pin(3u, true, 10000ULL * cycle, false);
				expect(act == rdna4hdmiauto::HpdAction::ScheduleReprobe, "replug schedules debounced reprobe");
				expect(sm.poll_reprobe_due(10000ULL * cycle + 500ULL), "reprobe enters Probing");
			}
			sm.set_probing_hpd(3u);

			expect(rdna4det::program_multi_pipe_det(hw.detHw(), plan.crbPlan) == rdna4det::kOk,
			       "dual-display CRB/DET programming succeeds");
			expect(hw.maxLiveCrbSum <= rdna4det::kHardwareCrbBudgetSegs,
			       "live CRB sum never exceeds 21 segments during single->dual transition");

			// Light secondary OTG1 and bring up secondary plane with VRAM A/B flips.
			hw.setOtgActive(1u, true);
			const auto pcfg = makeSecondaryPlaneCfg(1u, 1u, 2560u, 1440u, 241500u,
			                                        plan.heads[1].detSegsPrimary);
			const auto br = rdna4secplane::bringup_secondary_plane(hw.planeHw(), pcfg);
			expect(br.status == rdna4secplane::Status::Ok && !br.rolledBack,
			       "secondary plane bringup succeeds");
			expect(rdna4secplane::flip_secondary_plane(hw.planeHw(), 1u, pcfg.buffers.mcB) &&
			       rdna4secplane::flip_secondary_plane(hw.planeHw(), 1u, pcfg.buffers.mcA),
			       "secondary plane A/B page flips succeed");
			sm.complete_probe(rt, mode1440, true, true);
			expect(sm.state == rdna4hdmiauto::DualDisplayState::Active, "dual display reaches Active");

			// Step B: Hot-unplug secondary -> rollback plane (with HUBP drain) -> disable OTG1 ->
			// zero DET1 -> reclaim full single-pipe DET0!
			expect(sm.on_hpd_event_for_pin(3u, false, 10000ULL * cycle + 5000ULL, false) ==
			       rdna4hdmiauto::HpdAction::Teardown, "hot-unplug triggers Teardown");
			const auto rb = rdna4secplane::rollback_secondary_plane(hw.planeHw(), 1u, 1u, 2560u, 1440u);
			expect(rb.drainedOk && rb.mpccIdle && rb.hubpClkOff, "secondary plane rollback drains cleanly");
			expect(rdna4hdmiauto::disable_secondary_otg(hw.detHw(), 1u, 0u), "secondary OTG1 disabled");
			expect(rdna4det::zero_inactive_pipe_det(hw.detHw(), 1u) == rdna4det::kOk, "inactive DET1 zeroed");

			const auto singlePlan = rdna4det::plan_single_pipe_crb(0u, 4u, 17u);
			expect(singlePlan.status == rdna4det::kOk &&
			       rdna4det::program_multi_pipe_det(hw.detHw(), singlePlan) == rdna4det::kOk,
			       "single-pipe DET0 reclaimed after unplug");
			expect(hw.isOtgActive(0u) && !hw.isOtgActive(1u), "OTG0 stays lit while OTG1 is off");
		}

		expect(hw.deniedWrites == 0u && hw.hazardTouches == 0u && hw.primaryOtgDisables == 0u,
		       "5x dual-display hotplug cycles: 0 denied writes, 0 0x52ef hazards, 0 Primary OTG0 disables");
	}
}

// Scenario 2: 1 -> 2 -> 3 -> 4 -> 3 (middle unplug) -> 4 -> 1 screen topology transitions
// backed by real DML 2.1 3-stream & 4-stream solves across Navi 44, Navi 48, and RX 9070 GRE.
void test_sim_3_and_4_screen_topology_transitions() {
	// Verify real DML 2.1 solves 3-screen (1440p + 1080p + 1080p) and 4-screen (4x 1080p60) on Navi 44.
	{
		rdna4dml::Input in3 {};
		in3.soc = makeDmlSoc(32u, 16u);
		in3.count = 3u;
		in3.enableFams2 = true;
		in3.enableSubVp = false;
		in3.streams[0] = makeDmlStream(2560u, 1440u, 2720u, 1481u, 241500u, rdna4dml::Link::DpHbr2, 8u, 4u);
		in3.streams[1] = makeDmlStream(1920u, 1080u, 2200u, 1125u, 148500u, rdna4dml::Link::DpHbr2, 8u, 4u);
		in3.streams[2] = makeDmlStream(1920u, 1080u, 2200u, 1125u, 148500u, rdna4dml::Link::HdmiTmds, 8u, 0u);
		rdna4dml::Result out3 {};
		expect(rdna4dml::solve(in3, out3), "Navi44 DML2.1 solves 3-screen (1440p + 2x 1080p)");

		rdna4dml::Input in4 = in3;
		in4.count = 4u;
		in4.streams[0] = makeDmlStream(1920u, 1080u, 2200u, 1125u, 148500u, rdna4dml::Link::DpHbr2, 8u, 4u);
		in4.streams[3] = makeDmlStream(1920u, 1080u, 2200u, 1125u, 148500u, rdna4dml::Link::DpHbr2, 8u, 4u);
		rdna4dml::Result out4 {};
		expect(rdna4dml::solve(in4, out4), "Navi44 DML2.1 solves 4-screen (4x 1080p60)");
	}

	// Simulate live 1 -> 2 -> 3 -> 4 -> 3 (unplug head 1) -> 4 -> 1 CRB/DET transitions on Navi 44,
	// Navi 48, and RX 9070 GRE (24-ch / 48 MiB physical MALL -> 32 MiB display MALL).
	const struct { amdgpu::AsicId asic; uint32_t umc; } skus[3] = {
		{ amdgpu::AsicId::Navi44, 16u },
		{ amdgpu::AsicId::Navi48, 32u },
		{ amdgpu::AsicId::Navi48, 24u },
	};

	for (const auto &sku : skus) {
		SimDcn41Hw hw;
		hw.initSinglePrimaryBoot(4u, 17u);

		rdna4multi::AllocatorConfig cfg {};
		cfg.maxDispClkKhz = 2000000u;
		cfg.maxDppClkKhz = 2000000u;
		cfg.allowOdmCombine = false;
		cfg.allowMst = true;
		cfg.compbufSegs = 4u;
		cfg.mall = rdna4multi::query_mall_profile(sku.asic, sku.umc);
		expect(cfg.mall.valid, "SKU MALL profile valid");

		rdna4multi::DisplayRequest all4[4] {};
		all4[0] = makeDisplayReq(10u, 0u, 3840u, 2160u, 594000u, true, true, 0u);
		all4[1] = makeDisplayReq(20u, 1u, 2560u, 1440u, 241500u, true, false, 1u);
		all4[2] = makeDisplayReq(30u, 2u, 1920u, 1080u, 148500u, true, false, 2u);
		all4[3] = makeDisplayReq(40u, 3u, 1920u, 1080u, 148500u, false, false, 3u);

		// Scale up 2 -> 3 -> 4 displays.
		for (uint32_t n = 2u; n <= 4u; ++n) {
			const auto plan = rdna4multi::allocate_pipes(all4, n, cfg);
			expect(plan.status == rdna4multi::AllocStatus::Ok && plan.totalPipesUsed == n,
			       "scale-up N-screen pipe plan succeeds");
			expect(rdna4det::program_multi_pipe_det(hw.detHw(), plan.crbPlan) == rdna4det::kOk,
			       "scale-up N-screen CRB/DET programming succeeds");
			hw.setOtgActive(n - 1u, true);
			expect(hw.maxLiveCrbSum <= rdna4det::kHardwareCrbBudgetSegs,
			       "CRB sum <= 21 during scale-up");
		}

		// Unplug middle display (head 1 / OTG1) while heads 0, 2, 3 remain live.
		hw.setOtgActive(1u, false);
		expect(rdna4det::zero_inactive_pipe_det(hw.detHw(), 1u) == rdna4det::kOk, "unplugged head 1 DET zeroed");
		rdna4multi::DisplayRequest dropMid[4] { all4[0], all4[2], all4[3], {} };
		const auto plan3 = rdna4multi::allocate_pipes(dropMid, 3u, cfg);
		expect(plan3.status == rdna4multi::AllocStatus::Ok && plan3.totalPipesUsed == 3u &&
		       plan3.heads[0].otg == 0u && plan3.heads[1].otg == 2u && plan3.heads[2].otg == 3u,
		       "middle unplug preserves OTG0/2/3 without disturbing live heads");
		expect(rdna4det::program_multi_pipe_det(hw.detHw(), plan3.crbPlan) == rdna4det::kOk,
		       "3-head CRB rebalance succeeds after middle unplug");

		// Replug head 1 back to 4 screens, then tear down back to 1 screen.
		const auto plan4Again = rdna4multi::allocate_pipes(all4, 4u, cfg);
		expect(plan4Again.status == rdna4multi::AllocStatus::Ok &&
		       rdna4det::program_multi_pipe_det(hw.detHw(), plan4Again.crbPlan) == rdna4det::kOk,
		       "4-screen replug CRB programming succeeds");
		hw.setOtgActive(1u, true);
		for (uint32_t p = 1u; p < 4u; ++p) {
			hw.setOtgActive(p, false);
			expect(rdna4det::zero_inactive_pipe_det(hw.detHw(), p) == rdna4det::kOk, "teardown DET zeroed");
		}
		const auto plan1 = rdna4multi::allocate_pipes(all4, 1u, cfg);
		expect(plan1.status == rdna4multi::AllocStatus::Ok &&
		       rdna4det::program_multi_pipe_det(hw.detHw(), plan1.crbPlan) == rdna4det::kOk,
		       "return to 1-screen full DET0 succeeds");
		expect(hw.deniedWrites == 0u && hw.hazardTouches == 0u && hw.primaryOtgDisables == 0u &&
		       hw.maxLiveCrbSum <= rdna4det::kHardwareCrbBudgetSegs,
		       "1->2->3->4->3->4->1 transitions clean with zero hazards/overruns");
	}
}

// Scenario 3: 2:1 ODM Combine (4K@240Hz DSC 8-slice) + 2 additional screens (all 4 pipes)
// -> live ODM register programming + downgrade to 4K@120Hz 1:1 bypass.
void test_sim_odm_plus_multi_display_and_downgrade() {
	SimDcn41Hw hw;
	hw.initSinglePrimaryBoot(4u, 17u);

	rdna4multi::AllocatorConfig cfg {};
	cfg.maxDispClkKhz = 2000000u;
	cfg.maxDppClkKhz = 2000000u;
	cfg.allowOdmCombine = true;
	cfg.compbufSegs = 4u;
	cfg.mall = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, 32u);

	rdna4multi::DisplayRequest reqs[4] {};
	reqs[0] = makeDisplayReq(1u, 0u, 3840u, 2160u, 2199000u, true, true, 0u);
	reqs[0].dscEnabled = true; reqs[0].dscSlicesH = 8u; reqs[0].dscBppX16 = 192u;
	reqs[1] = makeDisplayReq(2u, 1u, 2560u, 1440u, 241500u, true);
	reqs[2] = makeDisplayReq(3u, 3u, 1920u, 1080u, 148500u, false);

	const auto planOdm = rdna4multi::allocate_pipes(reqs, 3u, cfg);
	expect(planOdm.status == rdna4multi::AllocStatus::Ok && planOdm.totalPipesUsed == 4u &&
	       planOdm.heads[0].odmCombine && planOdm.heads[0].otg == 0u && planOdm.heads[0].partnerPipe == 1u &&
	       planOdm.heads[1].otg == 2u && planOdm.heads[2].otg == 3u,
	       "2:1 ODM 4K240 + 1440p + 1080p allocates all 4 pipes cleanly");
	expect(rdna4det::program_multi_pipe_det(hw.detHw(), planOdm.crbPlan) == rdna4det::kOk,
	       "4-pipe ODM+2-head CRB programming succeeds");

	const auto odmRegs = rdna4multi::compute_odm_combine_regs(0u, 0u, 1u, 3840u, 2160u, true, true, 8u, 720u);
	expect(odmRegs.valid && rdna4multi::program_odm_combine(hw.odmHw(), odmRegs),
	       "program_odm_combine programs 2:1 ODM cleanly");
	hw.setOtgActive(2u, true);
	hw.setOtgActive(3u, true);

	// Downgrade Primary from 4K@240Hz to 4K@120Hz (1188 MHz <= 2000 MHz -> 1:1 bypass) and free partner Pipe 1.
	const auto bypassRegs = rdna4multi::compute_odm_combine_regs(0u, 0u, 1u, 3840u, 2160u, false);
	expect(bypassRegs.valid && rdna4multi::program_odm_combine(hw.odmHw(), bypassRegs),
	       "1:1 bypass teardown detaches partner pipe 1");
	reqs[0].pixelClockKhz = 1188000u;
	reqs[0].dscEnabled = false; reqs[0].dscSlicesH = 0u;
	const auto planBypass = rdna4multi::allocate_pipes(reqs, 3u, cfg);
	expect(planBypass.status == rdna4multi::AllocStatus::Ok && !planBypass.heads[0].odmCombine &&
	       planBypass.totalPipesUsed == 3u,
	       "downgrade to 4K120 drops ODM combine and uses 3 pipes");
	expect(rdna4det::program_multi_pipe_det(hw.detHw(), planBypass.crbPlan) == rdna4det::kOk,
	       "CRB rebalance after ODM downgrade succeeds");
	expect(hw.deniedWrites == 0u && hw.hazardTouches == 0u && hw.maxLiveCrbSum <= 21u,
	       "ODM multi-display lifecycle has zero allowlist/hazard/CRB violations");
}

// Scenario 4: DP 1.4/2.1 MST Hub (3 MST sinks on DIG0) + 1 SST HDMI (DIG3) with live unplug & VCPI compaction.
void test_sim_mst_hub_plus_hdmi_live_rebalance() {
	using namespace rdna4multi::mst;
	SimDcn41Hw hw;
	hw.initSinglePrimaryBoot(4u, 17u);

	VcpiTable vcpi {};
	vcpi.init(8100000u, 4u, false, false, true); // 4-lane HBR3 (60 PBN/slot)
	const uint32_t pbn1440 = calc_pbn_uncompressed_rgb(241500u, 8u);
	const uint32_t pbn1080 = calc_pbn_uncompressed_rgb(148500u, 8u);
	VcpiEntry e1 {}, e2 {}, e3 {};
	expect(vcpi.allocate(1u, pbn1440, &e1) == MstStatus::Ok &&
	       vcpi.allocate(2u, pbn1080, &e2) == MstStatus::Ok &&
	       vcpi.allocate(3u, pbn1080, &e3) == MstStatus::Ok,
	       "MST HBR3 hub allocates 1440p + 2x 1080p VCPI slots");

	rdna4multi::AllocatorConfig cfg {};
	cfg.maxDispClkKhz = 2000000u;
	cfg.maxDppClkKhz = 2000000u;
	cfg.allowMst = true;
	cfg.compbufSegs = 4u;
	cfg.mall = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi44, 16u);

	rdna4multi::DisplayRequest mix[4] {};
	mix[0] = makeDisplayReq(101u, 0u, 2560u, 1440u, 241500u, true, true, 0u);
	mix[0].isMst = true; mix[0].mstVcpi = e1.vcpi;
	mix[1] = makeDisplayReq(102u, 0u, 1920u, 1080u, 148500u, true);
	mix[1].isMst = true; mix[1].mstVcpi = e2.vcpi;
	mix[2] = makeDisplayReq(103u, 0u, 1920u, 1080u, 148500u, true);
	mix[2].isMst = true; mix[2].mstVcpi = e3.vcpi;
	mix[3] = makeDisplayReq(201u, 3u, 1920u, 1080u, 148500u, false);

	const auto plan4 = rdna4multi::allocate_pipes(mix, 4u, cfg);
	expect(plan4.status == rdna4multi::AllocStatus::Ok && plan4.totalPipesUsed == 4u &&
	       rdna4det::program_multi_pipe_det(hw.detHw(), plan4.crbPlan) == rdna4det::kOk,
	       "3 MST (DIG0) + 1 SST HDMI (DIG3) allocates & programs CRB cleanly");
	for (uint32_t p = 1u; p < 4u; ++p) hw.setOtgActive(p, true);

	// Unplug MST stream 2 -> compact VCPI table -> zero its pipe DET -> rebalance 3-head CRB.
	expect(vcpi.release(e2.vcpi) == MstStatus::Ok && vcpi.active_count() == 2u,
	       "MST stream 2 VCPI released & compacted");
	hw.setOtgActive(plan4.heads[1].otg, false);
	expect(rdna4det::zero_inactive_pipe_det(hw.detHw(), plan4.heads[1].hubp) == rdna4det::kOk,
	       "unplugged MST stream 2 DET zeroed");
	rdna4multi::DisplayRequest mix3[4] { mix[0], mix[2], mix[3], {} };
	const auto plan3 = rdna4multi::allocate_pipes(mix3, 3u, cfg);
	expect(plan3.status == rdna4multi::AllocStatus::Ok && plan3.totalPipesUsed == 3u &&
	       rdna4det::program_multi_pipe_det(hw.detHw(), plan3.crbPlan) == rdna4det::kOk,
	       "post-unplug 2 MST + 1 SST HDMI rebalances CRB cleanly");
	expect(hw.deniedWrites == 0u && hw.hazardTouches == 0u && hw.maxLiveCrbSum <= 21u,
	       "MST+HDMI multi-display simulation has zero violations");
}

// Scenario 5: Fault injection during secondary bringup & ODM programming guarantees fail-closed
// rollback and complete Primary OTG0 isolation.
void test_sim_multi_display_fault_isolation() {
	// A. Secondary plane OPTC underflow & flip-stuck trigger automatic drained rollback; OTG0 untouched.
	for (int mode = 0; mode < 2; ++mode) {
		SimDcn41Hw hw;
		hw.initSinglePrimaryBoot(4u, 17u);
		const uint32_t dualDets[rdna4det::kNumPipes] = { 14u, 3u, 0u, 0u };
		const auto dualCrb = rdna4det::plan_crb_distribution(0x3u, 4u, dualDets);
		expect(dualCrb.status == rdna4det::kOk &&
		       rdna4det::program_multi_pipe_det(hw.detHw(), dualCrb) == rdna4det::kOk,
		       "fault-injection dual CRB setup succeeds");
		hw.setOtgActive(1u, true);
		hw.injectFlipStuck = (mode == 0);
		hw.injectOptcUnderflow = (mode == 1);

		const auto pcfg = makeSecondaryPlaneCfg(1u, 1u, 1920u, 1080u, 148500u, 3u);
		const auto br = rdna4secplane::bringup_secondary_plane(hw.planeHw(), pcfg);
		expect(br.status != rdna4secplane::Status::Ok && br.rolledBack && br.drainedOk,
		       mode == 0 ? "flip-stuck secondary plane rolls back with clean HUBP drain"
		                 : "OPTC1 underflow secondary plane rolls back with clean HUBP drain");
		expect(rdna4hdmiauto::disable_secondary_otg(hw.detHw(), 1u, 0u) &&
		       rdna4det::zero_inactive_pipe_det(hw.detHw(), 1u) == rdna4det::kOk,
		       "fault rollback disables OTG1 and reclaims DET1");
		const auto recPlan = rdna4det::plan_single_pipe_crb(0u, 4u, 17u);
		expect(rdna4det::program_multi_pipe_det(hw.detHw(), recPlan) == rdna4det::kOk,
		       "Primary reclaims full 17-seg DET0 after secondary fault");
		expect(hw.isOtgActive(0u) && !hw.isOtgActive(1u) &&
		       hw.primaryOtgDisables == 0u && hw.deniedWrites == 0u && hw.hazardTouches == 0u,
		       "Primary OTG0 completely isolated from secondary bringup faults");
	}

	// B. Mid-sequence ODM write error rolls back OPTC_DATA_SOURCE_SELECT and releases OTG lock.
	{
		SimDcn41Hw hw;
		hw.initSinglePrimaryBoot(4u, 17u);
		const uint32_t priorSrc = hw.rdRaw(2u, rdna4multi::kSeg2Optc0DataSrcSel);
		hw.failOdmOnWrite = 8u;
		const auto odmRegs = rdna4multi::compute_odm_combine_regs(0u, 0u, 1u, 3840u, 2160u, true, true, 8u, 720u);
		expect(!rdna4multi::program_odm_combine(hw.odmHw(), odmRegs),
		       "mid-sequence ODM write fault returns failure");
		expect(hw.rdRaw(2u, rdna4multi::kSeg2Optc0DataSrcSel) == priorSrc &&
		       hw.rdRaw(2u, rdna4multi::kSeg2Otg0MasterLock) == 0u &&
		       hw.primaryOtgDisables == 0u && hw.deniedWrites == 0u,
		       "ODM write fault rolls back OPTC source and releases OTG0 master lock");
	}
}

// Scenario 6: Joint multi-stream DML 2.1 planner (dcn41_multihead_dml.h) across
// Navi 44 (16-ch/32 MiB) and Navi 48 (32-ch/64 MiB), DP+HDMI, HDMI-primary -> DP hotplug,
// 3-head topologies, primary-first non-disruptive rejection, and blanked DET rollback.
void test_sim_joint_multihead_dml_and_blanked_det_rollback() {
	struct SocVariant {
		amdgpu::AsicId asic;
		uint32_t mallMiB;
		uint32_t dramCh;
		uint32_t umcCh;
	};
	const SocVariant variants[3] = {
		{ amdgpu::AsicId::Navi44, 32u,  8u,  8u },
		{ amdgpu::AsicId::Navi44, 32u, 16u, 16u },
		{ amdgpu::AsicId::Navi48, 64u, 32u, 32u },
	};

	auto makeSpec = [](uint32_t id, bool primary, bool isDp, uint32_t w, uint32_t h,
	                   uint32_t ht, uint32_t vt, uint32_t hf, uint32_t hs, uint32_t vf, uint32_t vs,
	                   uint32_t pclkKhz, uint8_t bpc, uint32_t otg, uint32_t dig, uint8_t dpRate = 0u) {
		rdna4mhdml::HeadStreamSpec sp {};
		sp.displayId = id;
		sp.isPrimary = primary;
		sp.isDp = isDp;
		sp.width = w;
		sp.height = h;
		sp.hTotal = ht;
		sp.vTotal = vt;
		sp.hFront = hf;
		sp.hSync = hs;
		sp.vFront = vf;
		sp.vSync = vs;
		sp.pixelClockKhz = pclkKhz;
		sp.bpc = bpc;
		sp.dpLanes = isDp ? 4u : 0u;
		sp.dpLinkRate = dpRate;
		sp.preferredOtg = otg;
		sp.dig = dig;
		sp.hpd = dig;
		return sp;
	};

	for (const auto &v : variants) {
		const rdna4dml::Soc soc = makeDmlSoc(v.mallMiB, v.dramCh);
		rdna4multi::AllocatorConfig cfg {};
		cfg.allowOdmCombine = true;
		cfg.allowMst = true;
		cfg.mall = rdna4multi::query_mall_profile(v.asic, v.umcCh);

		// A. Dual-head DP primary (2560x1600@60) + HDMI secondary (3840x2160@60) -> joint DML2.1 + plane bringup.
		{
			const rdna4mhdml::HeadStreamSpec specs[2] = {
				makeSpec(1u, true,  true,  2560u, 1600u, 2720u, 1646u, 48u, 32u, 3u, 6u, 268500u, 10u, 0u, 0u, 0x1Eu),
				makeSpec(2u, false, false, 3840u, 2160u, 4400u, 2250u, 176u, 88u, 8u, 10u, 594000u, 8u, 2u, 2u, 0u),
			};
			rdna4mhdml::JointPlan plan {};
			expect(rdna4mhdml::plan_joint_multihead(soc, specs, 2u, cfg, &plan) &&
			       plan.ok && plan.dmlSolved && plan.disarmFams2 && plan.headCount == 2u,
			       "joint DML2.1 solves DP 2560x1600@60 + HDMI 4K60 cleanly");
			const auto *secHead = rdna4mhdml::find_solved_head(plan, 2u);
			const auto *secPipe = rdna4mhdml::find_pipe_tuple(plan, 2u);
			const auto *priPipe = rdna4mhdml::find_pipe_tuple(plan, 1u);
			expect(secHead && secPipe && priPipe &&
			       priPipe->otg == 0u && secPipe->otg == 2u &&
			       secHead->hubpRegs[0].valid && secHead->hubpRegs[0].refcycPerHTotal > 0u &&
			       secHead->hubpRegs[0].refcycPerLineDeliveryL > 0u &&
			       secHead->globalSync.vstartupLines > 0u &&
			       secHead->detSegments[0] >= 1u &&
			       (plan.compbufSegments + priPipe->detSegsPrimary + secPipe->detSegsPrimary) <= 21u,
			       "joint DML2.1 outputs valid HUBP/TTU/GlobalSync and CRB<=21 with primary pinned on OTG0");

			// Feed joint DML2.1 plan directly into stateful DCN4.01 CRB + secondary plane bringup.
			SimDcn41Hw hw;
			hw.initSinglePrimaryBoot(4u, 17u);
			expect(rdna4det::program_multi_pipe_det(hw.detHw(), plan.topoPlan.crbPlan) == rdna4det::kOk,
			       "joint DML2.1 CRB plan programs cleanly on simulated DCN4.01");
			hw.setOtgActive(secPipe->otg, true);
			auto pcfg = makeSecondaryPlaneCfg(secPipe->hubp, secPipe->otg, 3840u, 2160u, 594000u,
			                                  secHead->detSegments[0]);
			pcfg.hTotal = 4400u;
			pcfg.vTotal = 2250u;
			pcfg.hBlankEnd = 4400u - 3840u - 176u;
			pcfg.hBlankStart = 4400u - 176u;
			pcfg.vBlankEnd = 2250u - 2160u - 8u;
			pcfg.vBlankStart = 2250u - 8u;
			pcfg.dmlHubp = &secHead->hubpRegs[0];
			pcfg.dmlTtu = &secHead->ttu[0];
			pcfg.dchubRefClkKhz = plan.dchubRefClkKhz;
			const auto br = rdna4secplane::bringup_secondary_plane(hw.planeHw(), pcfg);
			expect(br.status == rdna4secplane::Status::Ok && hw.deniedWrites == 0u &&
			       hw.hazardTouches == 0u && hw.maxLiveCrbSum <= 21u && hw.primaryOtgDisables == 0u,
			       "secondary plane bringup with joint DML2.1 regs succeeds with zero violations");
		}

		// B. Reverse boot order: single HDMI primary (OTG0) -> DP hotplug secondary (OTG1).
		{
			const rdna4mhdml::HeadStreamSpec specs[2] = {
				makeSpec(1u, true,  false, 3840u, 2160u, 4400u, 2250u, 176u, 88u, 8u, 10u, 594000u, 8u, 0u, 2u, 0u),
				makeSpec(2u, false, true,  2560u, 1600u, 2720u, 1646u, 48u, 32u, 3u, 6u, 268500u, 8u, 1u, 0u, 0x1Eu),
			};
			rdna4mhdml::JointPlan plan {};
			expect(rdna4mhdml::plan_joint_multihead(soc, specs, 2u, cfg, &plan) &&
			       plan.ok && plan.disarmFams2 &&
			       rdna4mhdml::find_pipe_tuple(plan, 1u)->otg == 0u &&
			       rdna4mhdml::find_pipe_tuple(plan, 2u)->otg == 1u,
			       "single-HDMI primary -> DP hotplug solves cleanly via joint DML2.1");
		}

		// C. 3-head mixed DP + HDMI + DP fits inside 21 CRB segments with valid HUBP/TTU on all heads.
		{
			const rdna4mhdml::HeadStreamSpec specs[3] = {
				makeSpec(1u, true,  true,  2560u, 1600u, 2720u, 1646u, 48u, 32u, 3u, 6u, 268500u, 8u, 0u, 0u, 0x1Eu),
				makeSpec(2u, false, false, 2560u, 1440u, 2720u, 1481u, 48u, 32u, 3u, 5u, 241500u, 8u, 1u, 1u, 0u),
				makeSpec(3u, false, true,  1920u, 1080u, 2200u, 1125u, 88u, 44u, 4u, 5u, 148500u, 8u, 2u, 2u, 0x14u),
			};
			rdna4mhdml::JointPlan plan {};
			expect(rdna4mhdml::plan_joint_multihead(soc, specs, 3u, cfg, &plan) &&
			       plan.ok && plan.headCount == 3u && plan.topoPlan.totalPipesUsed == 3u,
			       "3-head mixed DP+HDMI+DP solves cleanly via joint DML2.1");
		}

		// D. Primary-first non-disruptive arbitration: candidate exceeding TMDS 600 MHz ceiling is
		//    rejected by joint DML2.1 BEFORE touching hardware, while stepped-down rung passes.
		{
			const rdna4mhdml::HeadStreamSpec badSpecs[2] = {
				makeSpec(1u, true,  true,  2560u, 1600u, 2720u, 1646u, 48u, 32u, 3u, 6u, 268500u, 8u, 0u, 0u, 0x1Eu),
				makeSpec(2u, false, false, 3840u, 2160u, 4400u, 2250u, 176u, 88u, 8u, 10u, 594000u, 10u, 2u, 2u, 0u),
			};
			rdna4mhdml::JointPlan badPlan {};
			expect(!rdna4mhdml::plan_joint_multihead(soc, badSpecs, 2u, cfg, &badPlan) &&
			       !badPlan.ok && badPlan.failStage == rdna4mhdml::FailStage::DmlSolve &&
			       std::strcmp(rdna4mhdml::fail_stage_name(badPlan.failStage), "dml-solve") == 0,
			       "joint DML2.1 rejects over-TMDS 4K60 10bpc candidate with FailStage::DmlSolve");

			// Step down ONLY the secondary to 1080p60 10bpc (185.6 MHz TMDS) while primary is unchanged.
			const rdna4mhdml::HeadStreamSpec stepDown[2] = {
				badSpecs[0],
				makeSpec(2u, false, false, 1920u, 1080u, 2200u, 1125u, 88u, 44u, 4u, 5u, 148500u, 10u, 2u, 2u, 0u),
			};
			rdna4mhdml::JointPlan okPlan {};
			expect(rdna4mhdml::plan_joint_multihead(soc, stepDown, 2u, cfg, &okPlan) &&
			       okPlan.ok && okPlan.failStage == rdna4mhdml::FailStage::None,
			       "stepping down only the candidate secondary passes joint DML2.1 with primary untouched");
		}
	}

	// F. Self-aliased scratchInput regression + DSC high-refresh dual-head + exact FailStage diagnostics.
	{
		const rdna4dml::Soc soc8 = makeDmlSoc(32u, 8u);
		rdna4multi::AllocatorConfig cfg {};
		cfg.allowOdmCombine = true;
		cfg.allowMst = true;
		cfg.mall = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi44, 8u);

		// Calling plan_joint_multihead with soc aliasing scratchIn.soc must preserve soc (never zero it).
		auto *scratchIn = static_cast<rdna4dml::Input *>(std::calloc(1u, sizeof(rdna4dml::Input)));
		auto *scratchOut = static_cast<rdna4dml::Result *>(std::calloc(1u, sizeof(rdna4dml::Result)));
		expect(scratchIn != nullptr && scratchOut != nullptr, "heap scratch allocated");
		scratchIn->soc = soc8;
		const rdna4mhdml::HeadStreamSpec aliasedSpecs[2] = {
			makeSpec(1u, true,  true,  2560u, 1600u, 2720u, 1800u, 48u, 32u, 3u, 6u, 293760u, 10u, 0u, 1u, 0u),
			makeSpec(2u, false, false, 3840u, 2160u, 4400u, 2250u, 176u, 88u, 8u, 10u, 594000u, 8u, 1u, 2u, 0u),
		};
		rdna4mhdml::JointPlan aliasedPlan {};
		expect(rdna4mhdml::plan_joint_multihead(scratchIn->soc, aliasedSpecs, 2u, cfg, &aliasedPlan,
		                                        scratchIn, scratchOut) &&
		       aliasedPlan.ok && aliasedPlan.dmlSolved &&
		       aliasedPlan.failStage == rdna4mhdml::FailStage::None &&
		       aliasedPlan.topoStatus == rdna4multi::AllocStatus::Ok,
		       "plan_joint_multihead succeeds even when soc aliases scratchInput->soc");

		// High-refresh DSC primary (2560x1600@240Hz 4-slice DSC) + 4K60 HDMI TMDS on 8-ch Navi 44.
		rdna4mhdml::HeadStreamSpec dscSpecs[2] = {
			makeSpec(1u, true,  true,  2560u, 1600u, 2720u, 1800u, 48u, 32u, 3u, 6u, 1175050u, 10u, 0u, 1u, 0u),
			makeSpec(2u, false, false, 3840u, 2160u, 4400u, 2250u, 176u, 88u, 8u, 10u, 594000u, 8u, 1u, 2u, 0u),
		};
		dscSpecs[0].dscSlices = 4u;
		dscSpecs[0].dscBppX16 = 240u;
		rdna4mhdml::JointPlan dscPlan {};
		expect(rdna4mhdml::plan_joint_multihead(soc8, dscSpecs, 2u, cfg, &dscPlan,
		                                        scratchIn, scratchOut) &&
		       dscPlan.ok && dscPlan.dmlSolved && dscPlan.compbufSegments +
		       dscPlan.heads[0].detSegments[0] + dscPlan.heads[1].detSegments[0] <= 21u,
		       "8-ch Navi 44 joint DML2.1 solves 240Hz DSC DP + 4K60 HDMI TMDS cleanly");

		// BuildStream failure reports exact FailStage::BuildStream, head index, and detail code.
		rdna4mhdml::HeadStreamSpec badClkSpecs[2] = { aliasedSpecs[0], aliasedSpecs[1] };
		badClkSpecs[0].pixelClockKhz = 3000000u; // > 2.5 GHz ceiling
		rdna4mhdml::JointPlan badClkPlan {};
		expect(!rdna4mhdml::plan_joint_multihead(soc8, badClkSpecs, 2u, cfg, &badClkPlan,
		                                         scratchIn, scratchOut) &&
		       badClkPlan.failStage == rdna4mhdml::FailStage::BuildStream &&
		       badClkPlan.failHeadIndex == 0u && badClkPlan.failDetail == 3u &&
		       std::strcmp(rdna4mhdml::fail_stage_name(badClkPlan.failStage), "build-stream") == 0,
		       "over-range pixel clock reports FailStage::BuildStream idx=0 detail=3");

		// 8-BPP linear FP16 (dml2_444_64) primary + 4-BPP 4K60 secondary solves cleanly via joint DML2.1.
		rdna4mhdml::HeadStreamSpec fp16Specs[2] = { aliasedSpecs[0], aliasedSpecs[1] };
		fp16Specs[0].srcBytesPerPixel = 8u;
		rdna4mhdml::JointPlan fp16Plan {};
		expect(rdna4mhdml::plan_joint_multihead(soc8, fp16Specs, 2u, cfg, &fp16Plan,
		                                        scratchIn, scratchOut) &&
		       fp16Plan.ok && fp16Plan.dmlSolved &&
		       fp16Plan.heads[0].hubpRegs[0].valid && fp16Plan.heads[1].hubpRegs[0].valid &&
		       (fp16Plan.compbufSegments + fp16Plan.heads[0].detSegments[0] +
		        fp16Plan.heads[1].detSegments[0]) <= 21u,
		       "8-ch Navi 44 joint DML2.1 solves 8-BPP FP16 primary + 4-BPP 4K60 HDMI secondary");

		// DIG collision reports FailStage::TopoAlloc with DigConflict status.
		rdna4mhdml::HeadStreamSpec digClashSpecs[2] = { aliasedSpecs[0], aliasedSpecs[1] };
		digClashSpecs[1].dig = digClashSpecs[0].dig;
		rdna4mhdml::JointPlan digClashPlan {};
		expect(!rdna4mhdml::plan_joint_multihead(soc8, digClashSpecs, 2u, cfg, &digClashPlan,
		                                         scratchIn, scratchOut) &&
		       digClashPlan.failStage == rdna4mhdml::FailStage::TopoAlloc &&
		       digClashPlan.topoStatus == rdna4multi::AllocStatus::DigConflict &&
		       std::strcmp(rdna4mhdml::fail_stage_name(digClashPlan.failStage), "topo-alloc") == 0,
		       "DIG collision reports FailStage::TopoAlloc + AllocStatus::DigConflict");

		std::free(scratchOut);
		std::free(scratchIn);
	}

	// E. Blanked DET rollback (zero_blanked_pipe_det): refuses live unblanked pipe, temporarily
	//    re-clocks a gated blanked/drained pipe while OTG is still ticking so DET_CUR drops to 0,
	//    restores HUBP_CLK_CNTL, and leaves zero_inactive_pipe_det a clean no-op after OTG disable.
	{
		struct BlankedDetMock {
			std::unordered_map<uint32_t, uint32_t> regs;
			uint32_t detWrites = 0u;
			bool sawClockedWrite = false;
			uint32_t rd(uint32_t off) const {
				auto it = regs.find(off);
				return (it != regs.end()) ? it->second : 0u;
			}
			bool wr(uint32_t off, uint32_t val) {
				if (off == rdna4det::kSeg2Det0Ctrl + 2u) {
					++detWrites;
					const uint32_t req = val & rdna4det::kDetSizeMask;
					const uint32_t clk = rd(rdna4det::kSeg2Hubp0ClkCntl + 2u * rdna4det::kSeg2HubpStride);
					const uint32_t otg = rd(rdna4det::kSeg2Otg0Control + 2u * rdna4det::kSeg2OtgStride);
					if ((clk & rdna4det::kHubpClkEnableMask) == rdna4det::kHubpClkEnableMask &&
					    (otg & rdna4det::kOtgActiveMask) != 0u) {
						sawClockedWrite = true;
						regs[off] = req | (req << rdna4det::kDetCurShift);
					} else {
						// Unclocked or stopped OTG: DET_CUR stalls at old value (matches live HW status=4).
						regs[off] = (regs[off] & rdna4det::kDetCurMask) | req;
					}
					return true;
				}
				regs[off] = val;
				return true;
			}
			rdna4det::Hw hw() {
				return rdna4det::Hw {
					this,
					[](void *c, uint32_t o) -> uint32_t { return static_cast<BlankedDetMock *>(c)->rd(o); },
					[](void *c, uint32_t o, uint32_t v) -> bool { return static_cast<BlankedDetMock *>(c)->wr(o, v); },
					[](void *, uint32_t) {},
				};
			}
		} bm;
		bm.regs[rdna4det::kSeg2CompbufCtrl] = 0x00040101u;
		bm.regs[rdna4det::kSeg2Otg0Control + 0u * rdna4det::kSeg2OtgStride] = rdna4det::kOtgActiveMask;
		bm.regs[rdna4det::kSeg2Otg0Control + 2u * rdna4det::kSeg2OtgStride] = rdna4det::kOtgActiveMask;
		bm.regs[rdna4det::kSeg2Det0Ctrl + 0u] = 0x00000a0au;
		bm.regs[rdna4det::kSeg2Det0Ctrl + 2u] = 0x00000a0au;
		// Live unblanked pipe 2 -> must refuse with kSkippedMultiPipe.
		bm.regs[rdna4det::kSeg2Hubp0Cntl + 2u * rdna4det::kSeg2HubpStride] = 0x00000020u;
		bm.regs[rdna4det::kSeg2Hubp0ClkCntl + 2u * rdna4det::kSeg2HubpStride] = 0u;
		expect(rdna4det::zero_blanked_pipe_det(bm.hw(), 2u) == rdna4det::kSkippedMultiPipe && bm.detWrites == 0u,
		       "zero_blanked_pipe_det refuses unblanked pipe without touching DET");

		// Blanked + drained pipe 2 with HUBP clock gated off while OTG2 is still ticking -> succeeds!
		bm.regs[rdna4det::kSeg2Hubp0Cntl + 2u * rdna4det::kSeg2HubpStride] =
		    rdna4det::kHubpBlankEnBit | rdna4det::kHubpNoOutstandingBit | 0x20u;
		expect(rdna4det::zero_blanked_pipe_det(bm.hw(), 2u) == rdna4det::kOk &&
		       bm.sawClockedWrite &&
		       bm.regs[rdna4det::kSeg2Det0Ctrl + 2u] == 0u &&
		       bm.regs[rdna4det::kSeg2Hubp0ClkCntl + 2u * rdna4det::kSeg2HubpStride] == 0u,
		       "zero_blanked_pipe_det re-clocks blanked HUBP2 to drain DET2_CUR->0 and restores HUBP_CLK");

		// After OTG2 stops, zero_inactive_pipe_det is a zero-write kOk no-op.
		bm.regs[rdna4det::kSeg2Otg0Control + 2u * rdna4det::kSeg2OtgStride] = 0u;
		const uint32_t writesBefore = bm.detWrites;
		expect(rdna4det::zero_inactive_pipe_det(bm.hw(), 2u) == rdna4det::kOk &&
		       bm.detWrites == writesBefore,
		       "zero_inactive_pipe_det is a clean zero-write no-op after blanked DET drain");
	}

	// F. Runtime secondary rollback with live OTG2 & DPPCLK-gated DET latching:
	//    rollback_secondary_plane must zero DET2 (0xd -> 0) BEFORE gating HUBP2/DPPCLK2,
	//    so subsequent CRB rebalance (e.g. rollback target=6 with deferredCurMask) enters
	//    phase=grow (0 -> 6) and succeeds on the first try without status=4 shrink stall.
	{
		struct DppGatedRollbackMock {
			std::unordered_map<uint64_t, uint32_t> regs;
			bool sawClockedDetZero = false;
			bool sawUnclockedDetWrite = false;
			static uint64_t key(uint32_t seg, uint32_t off) {
				return (static_cast<uint64_t>(seg) << 32) | off;
			}
			uint32_t rd(uint32_t seg, uint32_t off) const {
				auto it = regs.find(key(seg, off));
				return (it != regs.end()) ? it->second : 0u;
			}
			bool wr(uint32_t seg, uint32_t off, uint32_t val) {
				const uint32_t hb = 2u * rdna4secplane::kSeg2HubpStride;
				const uint32_t mb = 2u * rdna4secplane::kSeg3MpccStride;
				if (seg == 2u && off == rdna4secplane::kSeg2Hubp0Cntl + hb) {
					uint32_t next = val;
					if ((val & rdna4secplane::kHubpBlankEnMask) != 0u) {
						next |= rdna4secplane::kHubpNoOutstandingReq | rdna4secplane::kHubpInBlankMask;
					}
					regs[key(seg, off)] = next;
					return true;
				}
				if (seg == 2u && off == rdna4secplane::kSeg2Hubp0ClkCntl + hb) {
					uint32_t next = val & ~rdna4secplane::kHubpClkStatusMask;
					if ((val & rdna4secplane::kHubpClkEnableMask) != 0u) next |= rdna4secplane::kHubpClkStatusMask;
					regs[key(seg, off)] = next;
					return true;
				}
				if (seg == 3u && off == rdna4secplane::kSeg3Mpcc0Control + mb) {
					regs[key(seg, off)] = val;
					regs[key(3u, rdna4secplane::kSeg3Mpcc0Status + mb)] =
					    ((val & 3u) == 0u) ? rdna4secplane::kMpccStatusIdleDisVal : 0u;
					return true;
				}
				if (seg == 2u && off == rdna4det::kSeg2Det0Ctrl + 0u) {
					const uint32_t req = val & rdna4det::kDetSizeMask;
					regs[key(seg, off)] = req | (req << rdna4det::kDetCurShift);
					return true;
				}
				if (seg == 2u && off == rdna4det::kSeg2Det0Ctrl + 2u) {
					const uint32_t req = val & rdna4det::kDetSizeMask;
					const bool dppOn = ((rd(1u, rdna4det::kSeg1DppClkCtrl) & (1u << (3u * 2u))) != 0u) &&
					                   ((rd(1u, rdna4det::kSeg1DppClk0DtoParam + 2u) & 0xFFFFu) != 0u);
					const bool hubpOn = (rd(2u, rdna4secplane::kSeg2Hubp0ClkCntl + hb) &
					                     rdna4secplane::kHubpClkEnableMask) == rdna4secplane::kHubpClkEnableMask;
					const bool otgOn = (rd(2u, rdna4det::kSeg2Otg0Control + 2u * rdna4det::kSeg2OtgStride) &
					                    rdna4det::kOtgActiveMask) != 0u;
					if (dppOn && hubpOn && otgOn) {
						if (req == 0u) sawClockedDetZero = true;
						regs[key(seg, off)] = req | (req << rdna4det::kDetCurShift);
					} else {
						sawUnclockedDetWrite = true;
						// Simulate real DCN 4.01 silicon: DET_CUR stalls when DPPCLK2/HUBP2_CLK are off.
						regs[key(seg, off)] = (rd(seg, off) & rdna4det::kDetCurMask) | req;
					}
					return true;
				}
				regs[key(seg, off)] = val;
				return true;
			}
			rdna4secplane::PlaneHw planeHw() {
				return rdna4secplane::PlaneHw {
					this,
					[](void *c, uint32_t s, uint32_t o) -> uint32_t {
						return static_cast<DppGatedRollbackMock *>(c)->rd(s, o);
					},
					[](void *c, uint32_t s, uint32_t o, uint32_t v) -> bool {
						return static_cast<DppGatedRollbackMock *>(c)->wr(s, o, v);
					},
					[](void *, uint32_t) {},
				};
			}
			rdna4det::Hw detHw() {
				rdna4det::Hw h {};
				h.cookie = this;
				h.rdSeg1 = [](void *c, uint32_t o) -> uint32_t {
					return static_cast<DppGatedRollbackMock *>(c)->rd(1u, o);
				};
				h.wrSeg1 = [](void *c, uint32_t o, uint32_t v) -> bool {
					return static_cast<DppGatedRollbackMock *>(c)->wr(1u, o, v);
				};
				h.rdSeg2 = [](void *c, uint32_t o) -> uint32_t {
					return static_cast<DppGatedRollbackMock *>(c)->rd(2u, o);
				};
				h.wrSeg2 = [](void *c, uint32_t o, uint32_t v) -> bool {
					return static_cast<DppGatedRollbackMock *>(c)->wr(2u, o, v);
				};
				h.delayUs = [](void *, uint32_t) {};
				return h;
			}
		} rm;
		const uint32_t hb2 = 2u * rdna4secplane::kSeg2HubpStride;
		rm.regs[DppGatedRollbackMock::key(1u, rdna4det::kSeg1DppClkCtrl)] = (1u << 0) | (1u << 6);
		rm.regs[DppGatedRollbackMock::key(1u, rdna4det::kSeg1DppClk0DtoParam + 2u)] = rdna4det::kDppClkDtoUnit;
		rm.regs[DppGatedRollbackMock::key(2u, rdna4det::kSeg2CompbufCtrl)] = 0x00040101u;
		rm.regs[DppGatedRollbackMock::key(2u, rdna4det::kSeg2Otg0Control + 0u * rdna4det::kSeg2OtgStride)] =
		    rdna4det::kOtgActiveMask;
		rm.regs[DppGatedRollbackMock::key(2u, rdna4det::kSeg2Otg0Control + 2u * rdna4det::kSeg2OtgStride)] =
		    0x00010201u;
		rm.regs[DppGatedRollbackMock::key(2u, rdna4det::kSeg2Det0Ctrl + 0u)] = 0x00000707u;
		rm.regs[DppGatedRollbackMock::key(2u, rdna4det::kSeg2Det0Ctrl + 2u)] = 0x00000d0du;
		rm.regs[DppGatedRollbackMock::key(2u, rdna4secplane::kSeg2Hubp0Cntl + hb2)] = 0x00000020u;
		rm.regs[DppGatedRollbackMock::key(2u, rdna4secplane::kSeg2Hubp0ClkCntl + hb2)] =
		    rdna4secplane::kHubpClkEnableMask | rdna4secplane::kHubpClkStatusMask;

		const auto rb = rdna4secplane::rollback_secondary_plane(rm.planeHw(), 2u, 2u, 3840u, 2160u);
		expect(rb.drainedOk && rb.detZeroed && rb.mpccIdle && rb.hubpClkOff &&
		       rm.sawClockedDetZero && !rm.sawUnclockedDetWrite &&
		       rm.rd(2u, rdna4det::kSeg2Det0Ctrl + 2u) == 0u &&
		       (rm.rd(1u, rdna4det::kSeg1DppClkCtrl) & (1u << 6)) == 0u &&
		       rm.rd(1u, rdna4det::kSeg1DppClk0DtoParam + 2u) == 0u,
		       "rollback_secondary_plane zeroes DET2 while DPPCLK2+HUBP2_CLK are active before gating clocks");

		// Subsequent standalone zero_blanked_pipe_det is a clean no-op.
		expect(rdna4det::zero_blanked_pipe_det(rm.detHw(), 2u) == rdna4det::kOk,
		       "zero_blanked_pipe_det is kOk no-op after rollback_secondary_plane drained DET2");

		// Post-rollback CRB rebalance to target=6 (with primary growing 7->14) enters phase=grow
		// on pipe 2 (0->6) and succeeds on the first try with deferredCurMask = 1<<2.
		rdna4det::CrbPlan rbPlan {};
		rbPlan.status = rdna4det::kOk;
		rbPlan.compbufSegs = 1u;
		rbPlan.detSegs[0] = 14u;
		rbPlan.detSegs[2] = 6u;
		rdna4det::DetDiag diag {};
		expect(rdna4det::program_multi_pipe_det(rm.detHw(), rbPlan, rdna4det::kDetPollBudgetUs, &diag, 1u << 2u) ==
		       rdna4det::kOk &&
		       rm.rd(2u, rdna4det::kSeg2Det0Ctrl + 0u) == 0x00000e0eu &&
		       rm.rd(2u, rdna4det::kSeg2Det0Ctrl + 2u) == 0x00000006u,
		       "post-rollback program_multi_pipe_det grows DET2 0->6 with deferredCurMask on first try");
	}

	// 4. Fail-closed DCC MCACHE disjointness verifier (prevents two live DCC heads colliding on MCACHE 0).
	{
		rdna4mhdml::HeadStreamSpec specs[2] {};
		specs[0].displayId = 1u;
		specs[0].dccEnable = true;
		specs[1].displayId = 3u;
		specs[1].dccEnable = true;

		rdna4mhdml::JointPlan jp {};
		jp.ok = true;
		jp.headCount = 2u;
		jp.heads[0].valid = true;
		jp.heads[0].displayId = 1u;
		jp.heads[0].dppCount = 1u;
		jp.heads[0].mcache[0] = { true, true, 0u, 15u, 0xFFFFu, 15u, 15u, 0xFFFFu };
		jp.heads[1].valid = true;
		jp.heads[1].displayId = 3u;
		jp.heads[1].dppCount = 1u;
		jp.heads[1].mcache[0] = { true, true, 1u, 15u, 0xFFFFu, 15u, 15u, 0xFFFFu };
		expect(rdna4mhdml::dcc_mcaches_disjoint(jp, specs, 2u),
		       "dcc_mcaches_disjoint accepts distinct MCACHE IDs (0 vs 1)");

		jp.heads[1].mcache[0].mcacheIdFirst = 0u;
		expect(!rdna4mhdml::dcc_mcaches_disjoint(jp, specs, 2u),
		       "dcc_mcaches_disjoint rejects colliding MCACHE ID 0 across two live DCC heads");

		// 2:1 ODM secondary (2 pipes) + 1-pipe primary:
		// sibling ODM pipes of one plane legitimately share that plane's MCACHE ID (1, 1);
		// distinct IDs (1, 2) also pass, while any overlap with primary MCACHE 0 fails.
		jp.heads[1].dppCount = 2u;
		jp.heads[1].mcache[0] = { true, true, 1u, 15u, 0xFFFFu, 15u, 15u, 0xFFFFu };
		jp.heads[1].mcache[1] = { true, true, 1u, 15u, 0xFFFFu, 15u, 15u, 0xFFFFu };
		expect(rdna4mhdml::dcc_mcaches_disjoint(jp, specs, 2u),
		       "dcc_mcaches_disjoint accepts 1-pipe primary (0) + 2:1 ODM secondary sharing plane MCACHE (1, 1)");
		jp.heads[1].mcache[1] = { true, true, 2u, 15u, 0xFFFFu, 15u, 15u, 0xFFFFu };
		expect(rdna4mhdml::dcc_mcaches_disjoint(jp, specs, 2u),
		       "dcc_mcaches_disjoint accepts 1-pipe primary (0) + 2:1 ODM secondary (1, 2)");
		jp.heads[1].mcache[1].mcacheIdFirst = 0u;
		expect(!rdna4mhdml::dcc_mcaches_disjoint(jp, specs, 2u),
		       "dcc_mcaches_disjoint rejects 2:1 ODM partner pipe colliding with primary MCACHE 0");

		// 5. Peer DCC preservation across transient post-modeset invalidation windows.
		uint8_t sw = 0u;
		bool dcc = false;
		rdna4mhdml::resolve_peer_dcc_state(false, false, true, sw, dcc);
		expect(dcc && sw == 3u,
		       "resolve_peer_dcc_state preserves peer DCC+SW_64KB_2D when live HUBP still scans DCC after invalidation");
		sw = 0u;
		dcc = false;
		rdna4mhdml::resolve_peer_dcc_state(false, true, false, sw, dcc);
		expect(dcc && sw == 3u,
		       "resolve_peer_dcc_state preserves peer DCC+SW_64KB_2D when peer DCC request is queued");
		sw = 3u;
		dcc = true;
		rdna4mhdml::resolve_peer_dcc_state(false, false, false, sw, dcc);
		expect(!dcc && sw == 3u,
		       "resolve_peer_dcc_state clears DCC while keeping tiled non-DCC swizzle when all DCC signals are false");
	}
}

} // namespace

int main() {
	test_sim_dual_display_dml_hpd_cycles();
	test_sim_3_and_4_screen_topology_transitions();
	test_sim_odm_plus_multi_display_and_downgrade();
	test_sim_mst_hub_plus_hdmi_live_rebalance();
	test_sim_multi_display_fault_isolation();
	test_sim_joint_multihead_dml_and_blanked_det_rollback();
	std::printf("dcn_multi_display_sim_test: %d checks, %d failed\n", gChecks, gFailed);
	return gFailed ? 1 : 0;
}
