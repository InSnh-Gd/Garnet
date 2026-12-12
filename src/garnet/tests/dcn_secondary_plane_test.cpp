// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host unit tests for dcn_secondary_plane_pure.h: VRAM A/B buffer validation,
// allowlist-verified secondary plane bringup order, verification gates,
// fail-closed rollback with HUBP_NO_OUTSTANDING_REQ drain, and hazard guard.
#include "dcn/dcn_secondary_plane_pure.h"
#include "dcn41_allow_ranges.h"

#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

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

struct WriteEvent {
	uint32_t seg;
	uint32_t off;
	uint32_t val;
};

struct MockPlaneHw {
	static constexpr uint32_t kSegBases[5] = {
		0x00000012u, 0x000000c0u, 0x000034c0u, 0x00009000u, 0x02403c00u
	};

	std::unordered_map<uint64_t, uint32_t> regs;
	std::vector<WriteEvent> writes;
	uint32_t deniedWrites = 0u;
	uint32_t hazardTouches = 0u;
	uint32_t optcSoftResetWrites = 0u;
	uint32_t gatedDppReads = 0u;
	uint32_t pipe = 1u;
	uint32_t otg = 1u;

	// Fault injection knobs
	bool flipStuck = false;
	bool earliestMismatch = false;
	bool detOverflow = false;
	bool compbufCfgErr = false;
	bool hubpUnderflow = false;
	bool optcUnderflow = false;
	bool dpgPendingStuck = false;
	bool drainTimeout = false;
	bool domainStartsOff = false;
	uint32_t detLatchDelayUs = 0u;
	uint32_t flipLatchDelayUs = 0u;
	uint32_t earliestLatchDelayUs = 0u;
	uint32_t dpgLatchDelayUs = 0u;
	uint32_t detSecSegs = 3u;
	uint32_t elapsedUs = 0u;
	uint32_t sleepStepCount = 0u;
	uint64_t pendingFlipTargetMc = 0ULL;
	uint32_t flipWriteStartUs = 0u;
	uint32_t dpgWriteStartUs = 0u;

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

	void init(uint32_t p, uint32_t o, uint32_t primaryPipe = 0u, uint32_t detPri = 14u, uint32_t detSec = 3u) {
		using namespace rdna4secplane;
		regs.clear();
		writes.clear();
		deniedWrites = 0u;
		hazardTouches = 0u;
		optcSoftResetWrites = 0u;
		gatedDppReads = 0u;
		pipe = p;
		otg = o;

		const uint32_t priHb = primaryPipe * kSeg2HubpStride;
		const uint32_t hb = pipe * kSeg2HubpStride;
		const uint32_t mb = pipe * kSeg3MpccStride;
		const uint32_t odmB = otg * rdna4det::kSeg2OdmStride;

		regs[key(1u, kSeg1DccgGateDisable6)] = 0x1u;
		regs[key(1u, kSeg1DppClkCtrl)] = 0x1u;
		regs[key(2u, kSeg2DcIpReqCntl)] = 0u;
		regs[key(2u, kSeg2Domain0PgConfig + pipe * 2u)] = domainStartsOff ? (1u << 8) : 1u;
		regs[key(2u, kSeg2Domain0PgStatus + pipe * 2u)] = domainStartsOff ? (2u << 30) : 0u;

		regs[key(2u, kSeg2HubpReq0VmAperLo + priHb)] = 0x00800000u;
		regs[key(2u, kSeg2HubpReq0VmAperHi + priHb)] = 0x0080ffffu;
		regs[key(2u, kSeg2HubpReq0VmL1Tlb + priHb)] = 0x00000010u;

		regs[key(2u, rdna4det::kSeg2WmUrgA)] = 0x00001234u;
		const uint32_t compVal = compbufCfgErr ? (rdna4det::kCompbufCfgErrMask | 0x101u) : 0x101u;
		regs[key(2u, rdna4det::kSeg2CompbufCtrl)] = compVal;
		const uint32_t priSegs = detOverflow ? 18u : detPri;
		regs[key(2u, rdna4det::kSeg2Det0Ctrl + primaryPipe)] = (priSegs << 8) | priSegs;
		detSecSegs = detSec;
		elapsedUs = 0u;
		sleepStepCount = 0u;
		pendingFlipTargetMc = 0ULL;
		flipWriteStartUs = 0u;
		dpgWriteStartUs = 0u;
		regs[key(2u, rdna4det::kSeg2Det0Ctrl + pipe)] = (detLatchDelayUs > 0u) ? detSec : ((detSec << 8) | detSec);

		regs[key(2u, kSeg2Hubp0Cntl + hb)] = kHubpNoOutstandingReq;
		regs[key(2u, kSeg2Hubp0ClkCntl + hb)] = 0u;
		regs[key(2u, kSeg2HubpReq0FlipCtrl + hb)] = flipStuck ? kFlipPendingMask : 0u;
		regs[key(2u, rdna4det::kSeg2Optc0Global + odmB)] = optcUnderflow ? rdna4det::kOptcUnderflowMask : 0u;
		regs[key(3u, kSeg3Mpcc0Status + mb)] = kMpccStatusIdleDisVal;
		regs[key(3u, kSeg3MpcOut0Mux + otg * kSeg3MpcOutStride)] = 0x400fu;
	}

	rdna4secplane::PlaneHw hw() {
		return rdna4secplane::PlaneHw {
			this,
			[](void *c, uint32_t seg, uint32_t off) -> uint32_t {
				using namespace rdna4secplane;
				auto *m = static_cast<MockPlaneHw *>(c);
				if (seg == 2u && off == rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) {
					++m->hazardTouches;
					return 0xFFFFFFFFu;
				}
				const uint32_t hb = m->pipe * kSeg2HubpStride;
				const uint32_t db = m->pipe * kSeg2DppStride;
				const uint32_t dpgB = m->otg * kSeg2DpgStride;
				if (seg == 2u && (off == kSeg2Dscl0LbMemCtrl + db || off == kSeg2Cm0Control + db)) {
					const uint32_t dppTop = m->regs[key(2u, kSeg2DppTop0Control + db)];
					if ((dppTop & kDppClockEnableBit) == 0u) ++m->gatedDppReads;
				}
				if (seg == 2u && off == rdna4det::kSeg2Det0Ctrl + m->pipe &&
				    m->detLatchDelayUs > 0u && m->elapsedUs >= m->detLatchDelayUs) {
					m->regs[key(seg, off)] = (m->detSecSegs << 8) | m->detSecSegs;
				}
				if (seg == 2u && off == kSeg2HubpReq0FlipCtrl + hb &&
				    !m->flipStuck && m->flipLatchDelayUs > 0u &&
				    m->elapsedUs >= m->flipWriteStartUs + m->flipLatchDelayUs) {
					m->regs[key(seg, off)] = 0u;
				}
				if (seg == 2u && (off == kSeg2HubpReq0EarliestLo + hb || off == kSeg2HubpReq0EarliestHi + hb) &&
				    !m->earliestMismatch && m->earliestLatchDelayUs > 0u &&
				    m->elapsedUs >= m->flipWriteStartUs + m->earliestLatchDelayUs) {
					m->regs[key(2u, kSeg2HubpReq0EarliestLo + hb)] =
					    static_cast<uint32_t>(m->pendingFlipTargetMc & 0xFFFFFFFFULL);
					m->regs[key(2u, kSeg2HubpReq0EarliestHi + hb)] =
					    static_cast<uint32_t>((m->pendingFlipTargetMc >> 32) & 0xFFFFULL);
				}
				if (seg == 2u && off == kSeg2Dpg0Status + dpgB &&
				    !m->dpgPendingStuck && m->dpgLatchDelayUs > 0u &&
				    m->elapsedUs >= m->dpgWriteStartUs + m->dpgLatchDelayUs) {
					m->regs[key(seg, off)] = 0u;
				}
				auto it = m->regs.find(key(seg, off));
				return (it != m->regs.end()) ? it->second : 0u;
			},
			[](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
				using namespace rdna4secplane;
				auto *m = static_cast<MockPlaneHw *>(c);
				if (seg == 2u && off == rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) {
					++m->hazardTouches;
					return false;
				}
				if (!allowedWrite(seg, off)) {
					++m->deniedWrites;
					return false;
				}
				m->writes.push_back(WriteEvent { seg, off, val });

				const uint32_t hb = m->pipe * kSeg2HubpStride;
				const uint32_t ob = m->otg * kSeg2OtgStride;
				const uint32_t odmB = m->otg * rdna4det::kSeg2OdmStride;
				const uint32_t dpgB = m->otg * kSeg2DpgStride;
				const uint32_t mb = m->pipe * kSeg3MpccStride;

				// Simulate hardware register side effects accurately.
				if (seg == 2u && off == kSeg2Domain0PgConfig + m->pipe * 2u) {
					m->regs[key(seg, off)] = val;
					if ((val & 1u) != 0u && (val & (1u << 8)) == 0u) {
						m->regs[key(2u, kSeg2Domain0PgStatus + m->pipe * 2u)] = 0u;
					}
					return true;
				}
				if (seg == 2u && off == kSeg2Otg0MasterLock + ob) {
					m->regs[key(seg, off)] = (val & 1u) ? (1u | kOtgLockStatusMask) : 0u;
					return true;
				}
				if (seg == 2u && off == kSeg2Hubp0Cntl + hb) {
					uint32_t next = val & ~kHubpUnderflowClear;
					if ((val & kHubpBlankEnMask) != 0u) {
						if (!m->drainTimeout) next |= kHubpNoOutstandingReq | kHubpInBlankMask;
						else next &= ~kHubpNoOutstandingReq;
					} else {
						next &= ~(kHubpNoOutstandingReq | kHubpInBlankMask);
						if (m->hubpUnderflow) next |= (1u << 28);
					}
					m->regs[key(seg, off)] = next;
					return true;
				}
				if (seg == 2u && off == kSeg2Hubp0ClkCntl + hb) {
					uint32_t next = val & ~kHubpClkStatusMask;
					if ((val & kHubpClkEnableMask) != 0u) next |= kHubpClkStatusMask;
					m->regs[key(seg, off)] = next;
					return true;
				}
				if (seg == 2u && off == kSeg2HubpReq0PriAddrLo + hb) {
					m->regs[key(seg, off)] = val;
					const uint32_t hi = m->regs[key(2u, kSeg2HubpReq0PriAddrHi + hb)];
					m->pendingFlipTargetMc = (static_cast<uint64_t>(hi & 0xFFFFu) << 32) | val;
					m->flipWriteStartUs = m->elapsedUs;
					if (m->flipStuck || m->flipLatchDelayUs > 0u) {
						m->regs[key(2u, kSeg2HubpReq0FlipCtrl + hb)] = kFlipPendingMask;
					} else {
						m->regs[key(2u, kSeg2HubpReq0FlipCtrl + hb)] = 0u;
					}
					if (!m->flipStuck && m->earliestLatchDelayUs == 0u) {
						if (m->earliestMismatch) {
							m->regs[key(2u, kSeg2HubpReq0EarliestLo + hb)] = val ^ 0x10000u;
							m->regs[key(2u, kSeg2HubpReq0EarliestHi + hb)] = hi;
						} else {
							m->regs[key(2u, kSeg2HubpReq0EarliestLo + hb)] = val;
							m->regs[key(2u, kSeg2HubpReq0EarliestHi + hb)] = hi;
						}
					}
					return true;
				}
				if (seg == 2u && off == rdna4det::kSeg2Optc0Global + odmB) {
					if ((val & rdna4det::kOptcSoftResetBit) != 0u) ++m->optcSoftResetWrites;
					uint32_t next = val & ~rdna4det::kOptcWriteClearMask;
					if (m->optcUnderflow) next |= rdna4det::kOptcUnderflowMask;
					m->regs[key(seg, off)] = next;
					return true;
				}
				if (seg == 2u && off == kSeg2Dpg0Control + dpgB) {
					m->regs[key(seg, off)] = val;
					m->dpgWriteStartUs = m->elapsedUs;
					m->regs[key(2u, kSeg2Dpg0Status + dpgB)] =
					    (m->dpgPendingStuck || (val == 0u && m->dpgLatchDelayUs > 0u)) ? kDpgPendingMask : 0u;
					return true;
				}
				if (seg == 3u && off == kSeg3Mpcc0Control + mb) {
					m->regs[key(seg, off)] = val;
					m->regs[key(3u, kSeg3Mpcc0Status + mb)] = ((val & 3u) == 0u) ? kMpccStatusIdleDisVal : 0u;
					return true;
				}
				m->regs[key(seg, off)] = val;
				return true;
			},
			[](void *c, uint32_t us) {
				auto *m = static_cast<MockPlaneHw *>(c);
				m->elapsedUs += us;
				if (us >= 1000u) ++m->sleepStepCount;
			},
		};
	}

	int findWriteIndex(uint32_t seg, uint32_t off, int after = -1) const {
		for (size_t i = static_cast<size_t>(after + 1); i < writes.size(); ++i) {
			if (writes[i].seg == seg && writes[i].off == off) return static_cast<int>(i);
		}
		return -1;
	}
};

rdna4secplane::BringupConfig makeValidConfig(uint32_t pipe = 1u, uint32_t otg = 1u) {
	rdna4secplane::BringupConfig cfg {};
	cfg.pipe = pipe;
	cfg.otg = otg;
	cfg.primaryPipe = 0u;
	cfg.width = 1920u;
	cfg.height = 1080u;
	cfg.pitchPx = rdna4secplane::aligned_pitch_px(cfg.width);
	cfg.hTotal = 2200u;
	cfg.vTotal = 1125u;
	cfg.hBlankStart = 2112u;
	cfg.hBlankEnd = 192u;
	cfg.vBlankStart = 1121u;
	cfg.vBlankEnd = 41u;
	cfg.pixelClockKhz = 148500u;
	cfg.refClkKhz = 100000u;
	cfg.plannedDetSegs = 3u;

	const uint64_t frameBytes = (static_cast<uint64_t>(cfg.pitchPx) * 4ULL * cfg.height + 0xFFFFULL) & ~0xFFFFULL;
	cfg.buffers.vramMcBase = 0x8000000000ULL;
	cfg.buffers.bar0LimitBytes = 256ULL << 20;
	cfg.buffers.primaryMc = cfg.buffers.vramMcBase + 0x00100000ULL;
	cfg.buffers.primaryBytes = 32ULL << 20;
	cfg.buffers.mcA = cfg.buffers.vramMcBase + 0x04000000ULL;
	cfg.buffers.mcB = cfg.buffers.mcA + frameBytes;
	cfg.buffers.frameBytes = frameBytes;
	return cfg;
}

void test_buffer_validation() {
	using namespace rdna4secplane;
	const BringupConfig base = makeValidConfig();
	expect(validate_secondary_buffers(base.buffers) == Status::Ok, "valid 64 KiB aligned A/B layout passes");

	{
		BufferLayout b = base.buffers;
		b.mcA += 4096ULL;
		expect(validate_secondary_buffers(b) == Status::BufferUnaligned, "unaligned mcA rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcB += 4096ULL;
		expect(validate_secondary_buffers(b) == Status::BufferUnaligned, "unaligned mcB rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcB = b.vramMcBase + b.bar0LimitBytes - 65536ULL;
		expect(validate_secondary_buffers(b) == Status::BufferOutsideBar0, "mcB exceeding BAR0 limit rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcA = b.vramMcBase - 65536ULL;
		expect(validate_secondary_buffers(b) == Status::BufferOutsideBar0, "mcA below VRAM base rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcB = b.mcA + 65536ULL;
		expect(validate_secondary_buffers(b) == Status::BufferOverlapAB, "overlapping A/B buffers rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcA = b.primaryMc + (16ULL << 20);
		expect(validate_secondary_buffers(b) == Status::BufferPrimaryOverlap, "mcA overlapping primary HUBP rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcB = b.primaryMc;
		expect(validate_secondary_buffers(b) == Status::BufferPrimaryOverlap, "mcB overlapping primary HUBP rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.frameBytes = kMaxFrameBytes + 65536ULL;
		expect(validate_secondary_buffers(b) == Status::InvalidArgs, "oversized frameBytes rejected");
	}
}

void test_vram_mc_bar0_conversions() {
	using namespace rdna4secplane;

	constexpr uint64_t kVramStart = 0x8000000000ULL;
	constexpr uint64_t kAllocOff  = 24ULL << 20;
	constexpr uint64_t kFrameBytes = 8ULL << 20;
	constexpr uint64_t kVramBases[2] = { 16ULL << 20, 64ULL << 20 };
	constexpr uint64_t kBar0Limits[2] = { 256ULL << 20, 16ULL << 30 };

	for (uint64_t vramBase : kVramBases) {
		for (uint64_t bar0Limit : kBar0Limits) {
			const uint64_t gpuVaA = kVramStart + vramBase + kAllocOff;
			const uint64_t gpuVaB = gpuVaA + kFrameBytes;

			uint64_t priMc = 0ULL;
			expect(bar0_off_to_mc(kVramStart, 0x00100000ULL, bar0Limit, &priMc) &&
			       priMc == kVramStart + 0x00100000ULL,
			       "console BAR0 offset converts to MC using vram_start");

			BufferLayout good {};
			good.mcA = gpuVaA;
			good.mcB = gpuVaB;
			good.frameBytes = kFrameBytes;
			good.vramMcBase = kVramStart;
			good.bar0LimitBytes = bar0Limit;
			good.primaryMc = priMc;
			good.primaryBytes = 8ULL << 20;
			expect(validate_secondary_buffers(good) == Status::Ok,
			       "real RDNA4 vram_start layout passes validate_secondary_buffers");

			// Passing BAR0 workspace offset (vramBase) as vramMcBase must fail with BufferOutsideBar0.
			BufferLayout buggy = good;
			buggy.vramMcBase = vramBase;
			expect(validate_secondary_buffers(buggy) == Status::BufferOutsideBar0,
			       "BAR0 workspace offset passed as vramMcBase fails with BufferOutsideBar0");

			// Roundtrip BAR0 offset <-> MC address using vram_start.
			uint64_t offA = 0ULL, offB = 0ULL, rtMcA = 0ULL, rtMcB = 0ULL;
			expect(mc_to_bar0_off(kVramStart, gpuVaA, kFrameBytes, bar0Limit, &offA) &&
			       offA == vramBase + kAllocOff,
			       "mc_to_bar0_off extracts exact BAR0 offset for buffer A");
			expect(mc_to_bar0_off(kVramStart, gpuVaB, kFrameBytes, bar0Limit, &offB) &&
			       offB == vramBase + kAllocOff + kFrameBytes,
			       "mc_to_bar0_off extracts exact BAR0 offset for buffer B");
			expect(bar0_off_to_mc(kVramStart, offA, bar0Limit, &rtMcA) && rtMcA == gpuVaA,
			       "bar0_off_to_mc roundtrips buffer A MC");
			expect(bar0_off_to_mc(kVramStart, offB, bar0Limit, &rtMcB) && rtMcB == gpuVaB,
			       "bar0_off_to_mc roundtrips buffer B MC");

			// Using vramBase instead of vram_start fails closed on reverse conversion.
			uint64_t badOff = 0xDEADBEEFULL;
			expect(!mc_to_bar0_off(vramBase, gpuVaA, kFrameBytes, bar0Limit, &badOff) && badOff == 0ULL,
			       "mc_to_bar0_off rejects vramBase as MC base");

			// Exact upper boundary of BAR0 succeeds; 1 byte past fails closed.
			const uint64_t endOff = bar0Limit - kFrameBytes;
			uint64_t endMc = 0ULL, endRt = 0ULL;
			expect(bar0_off_to_mc(kVramStart, endOff, bar0Limit, &endMc) &&
			       mc_to_bar0_off(kVramStart, endMc, kFrameBytes, bar0Limit, &endRt) &&
			       endRt == endOff,
			       "exact BAR0 upper boundary roundtrips cleanly");
			uint64_t overOff = 0xCAFEULL;
			expect(!mc_to_bar0_off(kVramStart, endMc + 1ULL, kFrameBytes, bar0Limit, &overOff) &&
			       overOff == 0ULL,
			       "mc_to_bar0_off fails closed 1 byte past BAR0 limit");
		}
	}

	// Fail-closed guards: zero vramMcBase, zero limit/bytes, null outputs, out-of-bounds, overflow.
	uint64_t out = 0x1234ULL;
	expect(!bar0_off_to_mc(0ULL, 0ULL, 256ULL << 20, &out) && out == 0ULL,
	       "bar0_off_to_mc rejects vramMcBase==0");
	out = 0x1234ULL;
	expect(!bar0_off_to_mc(kVramStart, 0ULL, 0ULL, &out) && out == 0ULL,
	       "bar0_off_to_mc rejects bar0Limit==0");
	expect(!bar0_off_to_mc(kVramStart, 0ULL, 256ULL << 20, nullptr),
	       "bar0_off_to_mc rejects null output");
	out = 0x1234ULL;
	expect(!bar0_off_to_mc(kVramStart, 256ULL << 20, 256ULL << 20, &out) && out == 0ULL,
	       "bar0_off_to_mc rejects bar0Off == bar0Limit");
	out = 0x1234ULL;
	expect(!bar0_off_to_mc(UINT64_MAX - (1ULL << 20), 65536ULL, 256ULL << 20, &out) && out == 0ULL,
	       "bar0_off_to_mc rejects vramMcBase + bar0Limit overflow");

	out = 0x1234ULL;
	expect(!mc_to_bar0_off(0ULL, kVramStart, 65536ULL, 256ULL << 20, &out) && out == 0ULL,
	       "mc_to_bar0_off rejects vramMcBase==0");
	out = 0x1234ULL;
	expect(!mc_to_bar0_off(kVramStart, kVramStart, 0ULL, 256ULL << 20, &out) && out == 0ULL,
	       "mc_to_bar0_off rejects bytes==0");
	out = 0x1234ULL;
	expect(!mc_to_bar0_off(kVramStart, kVramStart, 65536ULL, 0ULL, &out) && out == 0ULL,
	       "mc_to_bar0_off rejects bar0Limit==0");
	expect(!mc_to_bar0_off(kVramStart, kVramStart, 65536ULL, 256ULL << 20, nullptr),
	       "mc_to_bar0_off rejects null output");
	out = 0x1234ULL;
	expect(!mc_to_bar0_off(kVramStart, kVramStart - 65536ULL, 65536ULL, 256ULL << 20, &out) && out == 0ULL,
	       "mc_to_bar0_off rejects mc < vramMcBase");
	out = 0x1234ULL;
	expect(!mc_to_bar0_off(UINT64_MAX - (1ULL << 20), UINT64_MAX - 4096ULL, 65536ULL, 256ULL << 20, &out) &&
	       out == 0ULL,
	       "mc_to_bar0_off rejects mc + bytes overflow");
}

void test_hazard_guard() {
	using namespace rdna4secplane;
	MockPlaneHw mock;
	mock.init(1u, 1u);
	const PlaneHw hw = mock.hw();
	expect(is_hazard_seg(2u, rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2), "is_hazard_seg flags ODM_MEM_PWR_CTRL2");
	expect(!is_hazard_seg(1u, rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2), "is_hazard_seg ignores non-seg2");
	expect(safe_rd(hw, 2u, rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) == 0xFFFFFFFFu, "safe_rd blocks ODM_MEM_PWR_CTRL2");
	expect(!safe_wr(hw, 2u, rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2, 0u), "safe_wr blocks ODM_MEM_PWR_CTRL2");
	expect(mock.hazardTouches == 0u, "underlying MMIO callback never invoked for ODM_MEM_PWR_CTRL2");
}

void test_happy_bringup_all_secondary_pipes() {
	using namespace rdna4secplane;
	for (uint32_t pipe = 1u; pipe < kNumPipes; ++pipe) {
		const uint32_t otg = pipe;
		MockPlaneHw mock;
		mock.domainStartsOff = (pipe == 2u);
		mock.init(pipe, otg, /*primaryPipe=*/0u, /*detPri=*/14u, /*detSec=*/3u);
		const BringupConfig cfg = makeValidConfig(pipe, otg);

		const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
		expect(r.status == Status::Ok, "secondary plane bringup succeeds");
		expect(!r.rolledBack && r.drainedOk, "happy path does not roll back");
		expect(r.observedEarliestMc == cfg.buffers.mcA, "EARLIEST_INUSE matches mcA");
		expect(r.observedDetCur == 3u, "DET_CUR verified at planned 3 segments");
		expect(mock.deniedWrites == 0u, "zero allowlist-denied writes during secondary bringup");
		expect(mock.hazardTouches == 0u, "zero hazard register touches");
		expect(mock.optcSoftResetWrites == 0u, "OPTC SOFT_RESET bit 0 never touched");
		expect(mock.gatedDppReads == 0u, "DSCL/CM never read before DPP_TOP_CONTROL clock enable");

		const uint32_t hb = pipe * kSeg2HubpStride;
		const uint32_t db = pipe * kSeg2DppStride;
		const uint32_t ob = otg * kSeg2OtgStride;
		const uint32_t dpgB = otg * kSeg2DpgStride;
		const uint32_t mb = pipe * kSeg3MpccStride;
		const uint32_t muxReg = kSeg3MpcOut0Mux + otg * kSeg3MpcOutStride;
		const uint32_t cscReg = kSeg3MpcOut0CscMode + otg * kSeg3MpcOutCscStride;

		// Verify exact bringup sequence ordering.
		const int iDppClk = mock.findWriteIndex(1u, kSeg1DppClkCtrl);
		const int iBlank  = mock.findWriteIndex(2u, kSeg2Hubp0Cntl + hb);
		const int iHubpClk = mock.findWriteIndex(2u, kSeg2Hubp0ClkCntl + hb);
		const int iDppTop = mock.findWriteIndex(2u, kSeg2DppTop0Control + db);
		const int iLbMem  = mock.findWriteIndex(2u, kSeg2Dscl0LbMemCtrl + db);
		const int iCmCtl  = mock.findWriteIndex(2u, kSeg2Cm0Control + db);
		const int iOppCtl = mock.findWriteIndex(2u, kSeg2OppPipe0Control + dpgB);
		const int iDpgR   = mock.findWriteIndex(2u, kSeg2Dpg0ColourR + dpgB);
		const int iLock   = mock.findWriteIndex(2u, kSeg2Otg0MasterLock + ob);
		const int iAddrHi = mock.findWriteIndex(2u, kSeg2HubpReq0PriAddrHi + hb);
		const int iAddrLo = mock.findWriteIndex(2u, kSeg2HubpReq0PriAddrLo + hb);
		const int iMpcc   = mock.findWriteIndex(3u, kSeg3Mpcc0Control + mb);
		const int iMux    = mock.findWriteIndex(3u, muxReg);
		const int iCsc    = mock.findWriteIndex(3u, cscReg);
		const int iUnblank = mock.findWriteIndex(2u, kSeg2Hubp0Cntl + hb, iLock);
		const int iUnlock = mock.findWriteIndex(2u, kSeg2Otg0MasterLock + ob, iLock);
		const int iDpgOff = mock.findWriteIndex(2u, kSeg2Dpg0Control + dpgB, iUnlock);

		expect(iDppClk >= 0 && iBlank > iDppClk && iHubpClk > iBlank,
		       "order: DPPCLK -> BLANK_EN=1 -> HUBP_CLK");
		expect(iDppTop > iHubpClk && iLbMem > iDppTop && iCmCtl > iDppTop && iOppCtl > iCmCtl && iDpgR > iOppCtl,
		       "order: DPP_TOP clock -> DSCL/CM -> OPP clock -> DPG");
		expect(iLock > iDpgR && iAddrHi > iLock && iAddrLo == iAddrHi + 1,
		       "order: atomic OTG lock -> ADDR HI immediately before ADDR LO");
		expect(iMpcc > iAddrLo && iMux > iMpcc && iCsc > iMux && iUnblank > iCsc && iUnlock > iUnblank,
		       "order: MPCC + MPC_OUT_MUX + MPC_OUT_CSC (stride 0x0d) + UNBLANK inside OTG lock");
		expect(iDpgOff > iUnlock && mock.writes[static_cast<size_t>(iDpgOff)].val == 0u,
		       "order: DPG disabled only after unlock + verification");
	}
}

void test_verification_failures_and_rollback() {
	using namespace rdna4secplane;
	{
		MockPlaneHw lost;
		lost.init(1u, 1u);
		const uint32_t hclk = kSeg2Hubp0ClkCntl + kSeg2HubpStride;
		lost.regs[MockPlaneHw::key(2u, hclk)] = UINT32_MAX;
		const auto result = bringup_secondary_plane(lost.hw(), makeValidConfig(1u, 1u));
		expect(result.status == Status::MmioUnavailable && !result.rolledBack && !result.drainedOk &&
		       !lost.writes.empty() && lost.writes.back().off == kSeg2Hubp0Cntl + kSeg2HubpStride,
		       "unreadable HUBP clock stops plane programming without rollback or freeing live storage");
	}

	auto runCase = [&](const char *name, auto configureFault, Status wantStatus, bool wantDrained) {
		MockPlaneHw mock;
		configureFault(mock);
		mock.init(2u, 2u, /*primaryPipe=*/0u, /*detPri=*/14u, /*detSec=*/3u);
		const BringupConfig cfg = makeValidConfig(2u, 2u);
		const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
		expect(r.status == wantStatus, name);
		expect(r.rolledBack, "failure triggers fail-closed rollback");
		expect(r.drainedOk == wantDrained, "rollback reports exact NO_OUTSTANDING_REQ drain status");
		expect(mock.deniedWrites == 0u, "rollback writes stay 100% allowlisted");
		expect(mock.hazardTouches == 0u, "rollback never touches ODM_MEM_PWR_CTRL2");

		const uint32_t hb = 2u * kSeg2HubpStride;
		const uint32_t dpgB = 2u * kSeg2DpgStride;
		const uint32_t mb = 2u * kSeg3MpccStride;
		expect(mock.regs[MockPlaneHw::key(2u, kSeg2Dpg0Control + dpgB)] == kDpgSolidBlankCtrl,
		       "rollback restores DPG solid blank");
		expect((mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0Cntl + hb)] & kHubpBlankEnMask) != 0u,
		       "rollback blanks HUBP");
		expect((mock.regs[MockPlaneHw::key(3u, kSeg3Mpcc0TopSel + mb)] & 0x0fu) == 0x0fu,
		       "rollback detaches MPCC");
		expect((mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0ClkCntl + hb)] & kHubpClkEnableMask) == 0u,
		       "rollback gates HUBP clock");
		expect((mock.regs[MockPlaneHw::key(1u, kSeg1DppClkCtrl)] & (1u << 6)) == 0u,
		       "rollback disables DPPCLK");
		if (wantDrained) {
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PriAddrLo + hb)] == 0u &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PriAddrHi + hb)] == 0u,
			       "drained rollback zeroes primary surface address");
		} else {
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PriAddrLo + hb)] != 0u,
			       "undrained rollback preserves surface address rather than zeroing live DMA");
		}
	};

	runCase("FLIP_PENDING stuck triggers rollback",
	        [](MockPlaneHw &m) { m.flipStuck = true; },
	        Status::FlipPendingTimeout, true);
	runCase("EARLIEST_INUSE mismatch triggers rollback",
	        [](MockPlaneHw &m) { m.earliestMismatch = true; },
	        Status::EarliestMismatch, true);
	runCase("DET over 21-segment CRB budget triggers rollback",
	        [](MockPlaneHw &m) { m.detOverflow = true; },
	        Status::DetBudgetMismatch, true);
	runCase("COMPBUF CONFIG_ERROR triggers rollback",
	        [](MockPlaneHw &m) { m.compbufCfgErr = true; },
	        Status::DetBudgetMismatch, true);
	runCase("HUBP underflow triggers rollback",
	        [](MockPlaneHw &m) { m.hubpUnderflow = true; },
	        Status::UnderflowDetected, true);
	runCase("OPTC underflow triggers rollback",
	        [](MockPlaneHw &m) { m.optcUnderflow = true; },
	        Status::UnderflowDetected, true);
	runCase("DPG pending stuck triggers rollback",
	        [](MockPlaneHw &m) { m.dpgPendingStuck = true; },
	        Status::DpgPendingTimeout, true);
	runCase("NO_OUTSTANDING_REQ timeout escalates to RollbackDrainTimeout",
	        [](MockPlaneHw &m) { m.earliestMismatch = true; m.drainTimeout = true; },
	        Status::RollbackDrainTimeout, false);
}

void test_flip_and_blank() {
	using namespace rdna4secplane;
	MockPlaneHw mock;
	mock.init(1u, 1u);
	const BringupConfig cfg = makeValidConfig(1u, 1u);
	const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
	expect(r.status == Status::Ok, "bringup before flip/blank succeeds");

	expect(flip_secondary_plane(mock.hw(), 1u, cfg.buffers.mcB), "flip A -> B succeeds");
	expect(!flip_secondary_plane(mock.hw(), 1u, cfg.buffers.mcB + 4096ULL), "unaligned flip rejected");
	expect(set_secondary_plane_blank(mock.hw(), 1u, true), "blank waits for NO_OUTSTANDING_REQ");
	expect(set_secondary_plane_blank(mock.hw(), 1u, false), "unblank succeeds");

	mock.drainTimeout = true;
	expect(!set_secondary_plane_blank(mock.hw(), 1u, true), "blank fails closed if NO_OUTSTANDING_REQ times out");

	// Steps 6a/6b/6c/7 and flip_secondary_plane: 25 ms delayed VUPDATE latches (> old 20 ms cap)
	// must all succeed within the 50 ms adaptive budget using 1 ms sleep steps.
	MockPlaneHw delayed;
	delayed.flipLatchDelayUs = 25000u;
	delayed.earliestLatchDelayUs = 28000u;
	delayed.detLatchDelayUs = 30000u;
	delayed.dpgLatchDelayUs = 25000u;
	delayed.init(1u, 1u, /*primaryPipe=*/0u, /*detPri=*/10u, /*detSec=*/6u);
	BringupConfig delayedCfg = makeValidConfig(1u, 1u);
	delayedCfg.plannedDetSegs = 6u;
	const BringupResult dr = bringup_secondary_plane(delayed.hw(), delayedCfg);
	expect(dr.status == Status::Ok && dr.observedDetCur == 6u &&
	       dr.observedEarliestMc == delayedCfg.buffers.mcA && delayed.sleepStepCount >= 40u,
	       "Steps 6a/6b/6c/7 adaptively poll delayed 25+ ms VUPDATE latches within 50 ms budget");

	const uint32_t sleepsBeforeFlip = delayed.sleepStepCount;
	expect(flip_secondary_plane(delayed.hw(), 1u, delayedCfg.buffers.mcB) &&
	       delayed.sleepStepCount > sleepsBeforeFlip,
	       "flip_secondary_plane adaptively polls delayed 28 ms flip within 50 ms budget");
}

void test_power_domain_ip_request_rmw() {
	using namespace rdna4secplane;

	struct IpReqMock {
		uint32_t ipReq { 0u };
		uint32_t pgCfg { 1u << 8 };
		uint32_t pgStat { 0x80000000u };
		uint32_t gates { 8u };
		bool failPgCfg { false };
		static uint32_t rd(void *c, uint32_t seg, uint32_t off) {
			auto *m = static_cast<IpReqMock *>(c);
			if (seg == 1u && off == kSeg1DccgGateDisable6) return m->gates;
			if (seg != 2u) return 0u;
			if (off == kSeg2DcIpReqCntl) return m->ipReq;
			if (off == kSeg2Domain0PgConfig + 2u) return m->failPgCfg ? 0xFFFFFFFFu : m->pgCfg;
			if (off == kSeg2Domain0PgStatus + 2u) return m->pgStat;
			return 0u;
		}
		static bool wr(void *c, uint32_t seg, uint32_t off, uint32_t val) {
			auto *m = static_cast<IpReqMock *>(c);
			if (seg == 1u && off == kSeg1DccgGateDisable6) {
				m->gates = val;
				return true;
			}
			if (seg != 2u) return false;
			if (off == kSeg2DcIpReqCntl) {
				m->ipReq = val;
				return true;
			}
			if (off == kSeg2Domain0PgConfig + 2u) {
				if (m->gates != 10u || !(m->ipReq & 1u)) return false;
				m->pgCfg = val;
				if ((val & 1u) != 0u && (val & (1u << 8)) == 0u) {
					m->pgStat = 0u;
					// Simulate another power-domain bit toggling concurrently while IP_REQUEST_EN=1.
					m->ipReq |= (1u << 4);
				}
				return true;
			}
			return true;
		}
	};

	IpReqMock okMock {};
	PlaneHw hwOk { &okMock, IpReqMock::rd, IpReqMock::wr, nullptr };
	expect(ensure_pipe_power_domain_on(hwOk, 1u) && okMock.ipReq == (1u << 4),
	       "ensure_pipe_power_domain_on restores DC_IP_REQUEST_CNTL bit 0 via RMW preserving concurrent bits");

	IpReqMock failMock {};
	failMock.failPgCfg = true;
	PlaneHw hwFail { &failMock, IpReqMock::rd, IpReqMock::wr, nullptr };
	expect(!ensure_pipe_power_domain_on(hwFail, 1u) && (failMock.ipReq & 1u) == 0u,
	       "unreadable PG_CONFIG aborts before raising DC_IP_REQUEST_CNTL");
}

void test_cold_start_primary_plane_bringup() {
	using namespace rdna4secplane;

	constexpr uint64_t kVramStart = 0x8000000000ULL;
	constexpr uint64_t kConsoleOff = 0x00100000ULL;

	BringupConfig cfg = makeValidConfig(0u, 0u);
	cfg.primaryPipe = kNoPrimaryPipe;
	cfg.coldStartPrimary = true;
	cfg.plannedDetSegs = 14u;
	cfg.buffers.vramMcBase = kVramStart;
	cfg.buffers.bar0LimitBytes = 256ULL << 20;
	cfg.buffers.primaryMc = 0ULL;
	cfg.buffers.primaryBytes = 0ULL;
	expect(bar0_off_to_mc(kVramStart, kConsoleOff, cfg.buffers.bar0LimitBytes, &cfg.buffers.mcA) &&
	       cfg.buffers.mcA == kVramStart + kConsoleOff,
	       "cold-start primary derives console MC from vram_start + console BAR0 offset");
	cfg.buffers.mcB = 0ULL;

	// Single-buffer validation: accepted iff allowSingleBuffer == true.
	expect(validate_secondary_buffers(cfg.buffers, false) == Status::BufferUnaligned,
	       "secondary plane still requires distinct A/B buffers when allowSingleBuffer=false");
	expect(validate_secondary_buffers(cfg.buffers, true) == Status::Ok,
	       "primary cold-start accepts single boot console buffer when allowSingleBuffer=true");

	// Full primary cold-start on pipe=0, otg=0 with zeroed HUBP VM aperture registers:
	// must synthesize VM aperture from vram_start/bar0LimitBytes and succeed allowlisted.
	MockPlaneHw mock;
	mock.domainStartsOff = true;
	mock.init(0u, 0u, /*primaryPipe=*/0u, /*detPri=*/0u, /*detSec=*/14u);
	// Simulate unlit GOP: clear all HUBP VM aperture registers across every pipe.
	for (uint32_t p = 0u; p < 4u; ++p) {
		const uint32_t hb = p * kSeg2HubpStride;
		mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmAperLo + hb)] = 0u;
		mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmAperHi + hb)] = 0u;
		mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmL1Tlb + hb)] = 0u;
	}

	const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
	expect(r.status == Status::Ok && !r.rolledBack,
	       "cold-start primary plane bringup succeeds on pipe0/otg0 with zeroed GOP VM state");
	expect(mock.deniedWrites == 0u && mock.hazardTouches == 0u,
	       "cold-start primary plane bringup stays 100% allowlisted and hazard-free");
	const uint32_t wantVmLo = static_cast<uint32_t>((kVramStart >> 18) & 0x3FFFFFFFu);
	const uint32_t wantVmHi =
	    static_cast<uint32_t>(((kVramStart + cfg.buffers.bar0LimitBytes - 1ULL) >> 18) & 0x3FFFFFFFu);
	expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmAperLo)] == wantVmLo &&
	       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmAperHi)] == wantVmHi,
	       "cold-start primary synthesizes HUBP0 VM_APER_LO/HI from vram_start + BAR0 limit");
	expect(r.observedDetCur == 14u && r.observedEarliestMc == cfg.buffers.mcA,
	       "cold-start primary verifies DET segments and earliest in-use console MC address");
}

} // namespace

int main() {
	test_buffer_validation();
	test_vram_mc_bar0_conversions();
	test_hazard_guard();
	test_happy_bringup_all_secondary_pipes();
	test_verification_failures_and_rollback();
	test_flip_and_blank();
	test_power_domain_ip_request_rmw();
	test_cold_start_primary_plane_bringup();
	std::printf("dcn_secondary_plane_test: %d checks, %d failed\n", gChecks, gFailed);
	return gFailed ? 1 : 0;
}
