// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_multihead_dml.h: Joint multi-stream DML 2.1 planner and primary-first
// arbitration across 1..4 live DCN 4.01 displays.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dcn41_det_pure.h"
#include "dcn41_dml21_bridge.h"
#include "dcn_odm_mst_pure.h"

#if !defined(KERNEL)
#include <cstdlib>
#endif

class GarnetDriver;

namespace rdna4mhdml {

struct HeadStreamSpec {
	uint32_t displayId { 0u };
	bool     isPrimary { false };
	bool     isDp { false };
	bool     isHdmiFrl { false };
	uint32_t width { 0u };
	uint32_t height { 0u };
	uint32_t hTotal { 0u };
	uint32_t vTotal { 0u };
	uint32_t hFront { 0u };
	uint32_t hSync { 0u };
	uint32_t vFront { 0u };
	uint32_t vSync { 0u };
	uint32_t pixelClockKhz { 0u };
	uint32_t pitchPixels { 0u };
	uint8_t  bpc { 8u };
	uint8_t  dpLanes { 0u };
	uint8_t  dpLinkRate { 0u }; // DPCD code (0x06/0x0a/0x14/0x1e/0x01/0x04/0x02), or 0 for auto-min
	uint8_t  dscSlices { 0u };
	uint16_t dscBppX16 { 0u };
	uint16_t cursorWidth { 64u };
	uint32_t preferredOtg { rdna4multi::kPipeNone };
	uint32_t preferredPartnerPipe { rdna4multi::kPipeNone };
	uint32_t dig { rdna4multi::kPipeNone };
	uint32_t hpd { 0u };
	bool     forceOdm2to1 { false };
	int32_t  planeDepth { 0 }; // 0 = ARGB8888, 1 = ARGB2101010
	uint8_t  srcBytesPerPixel { 4u }; // 4 (32-bit RGB) or 8 (64-bit FP16)
	uint8_t  swizzleMode { 0u };      // 0 = SW_LINEAR, 3 = SW_64KB_2D
	bool     dccEnable { false };     // true = GFX12 Inline DCC (requires swizzleMode == 3)
	bool     outputYCbCr420 { false }; // true = HDMI TMDS YCbCr 4:2:0 output
};

struct SolvedHead {
	bool                     valid { false };
	uint32_t                 displayId { 0u };
	uint32_t                 dppCount { 0u };
	uint32_t                 odmCount { 0u };
	uint32_t                 detSegments[2] { 0u, 0u };
	uint32_t                 surfaceMallBytes { 0u };
	rdna4dml::PipeHubpRegs   hubpRegs[2] {};
	rdna4det::HubpTtuTiming  ttu[2] {};
	rdna4dml::PipeMcacheRegs mcache[2] {};
	rdna4dml::GlobalSync     globalSync {};
};

enum class FailStage : uint8_t {
	None = 0u,
	BadArgs,
	NoAsic,
	Oom,
	NoBoard,
	NoClocks,
	PrepareSoc,
	BuildStream,
	DmlSolve,
	CompbufLimit,
	BadDppOdm,
	PrimaryOdmDisrupt,
	CrbSumExceeded,
	TopoAlloc,
	PrimaryPinBroken,
};

inline const char *fail_stage_name(FailStage st) {
	switch (st) {
		case FailStage::None:              return "none";
		case FailStage::BadArgs:           return "bad-args";
		case FailStage::NoAsic:            return "no-asic";
		case FailStage::Oom:               return "oom";
		case FailStage::NoBoard:           return "no-board";
		case FailStage::NoClocks:          return "no-clocks";
		case FailStage::PrepareSoc:        return "prepare-soc";
		case FailStage::BuildStream:       return "build-stream";
		case FailStage::DmlSolve:          return "dml-solve";
		case FailStage::CompbufLimit:      return "compbuf-limit";
		case FailStage::BadDppOdm:         return "bad-dpp-odm";
		case FailStage::PrimaryOdmDisrupt: return "primary-odm-disrupt";
		case FailStage::CrbSumExceeded:    return "crb-sum-exceeded";
		case FailStage::TopoAlloc:         return "topo-alloc";
		case FailStage::PrimaryPinBroken:  return "primary-pin-broken";
	}
	return "unknown";
}

struct JointPlan {
	bool                       ok { false };
	bool                       dmlSolved { false };
	bool                       disarmFams2 { false };
	FailStage                  failStage { FailStage::None };
	uint32_t                   failHeadIndex { 0u };
	uint32_t                   failDetail { 0u };
	uint32_t                   headCount { 0u };
	uint32_t                   compbufSegments { 0u };
	uint32_t                   compbufReservedSpace64B { 0u };
	uint32_t                   dchubRefClkKhz { 0u };
	uint32_t                   requiredDispClkKhz { 0u };
	uint32_t                   requiredDppClkKhz { 0u };
	bool                       uclkPstateSupported { false };
	rdna4multi::AllocStatus    topoStatus { rdna4multi::AllocStatus::InvalidArgs };
	SolvedHead                 heads[rdna4dml::kMaxStreams] {};
	rdna4multi::MultiHeadPlan  topoPlan {};
};

inline uint32_t aligned_pitch_pixels(uint32_t pitchPixels, uint32_t width,
                                     uint8_t bytesPerPixel = 4u, uint8_t swizzleMode = 0u) {
	const uint32_t base = (pitchPixels >= width) ? pitchPixels : width;
	const uint32_t alignPx = (swizzleMode == 3u) ? 128u : ((bytesPerPixel == 8u) ? 32u : 64u);
	return (base + (alignPx - 1u)) & ~(alignPx - 1u);
}

inline uint8_t normalize_dp_lanes(uint8_t lanes) {
	return (lanes == 1u || lanes == 2u || lanes == 4u) ? lanes : 4u;
}

inline uint64_t dp_payload_kbps(rdna4dml::Link link, uint8_t lanes) {
	uint32_t laneKbps = 0u;
	bool isUhbr = false;
	switch (link) {
	case rdna4dml::Link::DpRbr:      laneKbps = 1620000u; break;
	case rdna4dml::Link::DpHbr:      laneKbps = 2700000u; break;
	case rdna4dml::Link::DpHbr2:     laneKbps = 5400000u; break;
	case rdna4dml::Link::DpHbr3:     laneKbps = 8100000u; break;
	case rdna4dml::Link::DpUhbr10:   laneKbps = 10000000u; isUhbr = true; break;
	case rdna4dml::Link::DpUhbr13_5: laneKbps = 13500000u; isUhbr = true; break;
	case rdna4dml::Link::DpUhbr20:   laneKbps = 20000000u; isUhbr = true; break;
	default: return 0ULL;
	}
	const uint64_t raw = static_cast<uint64_t>(laneKbps) * static_cast<uint64_t>(lanes);
	return isUhbr ? (raw * 128ULL) / 132ULL : (raw * 8ULL) / 10ULL;
}

inline rdna4dml::Link dp_rate_code_to_dml_link(uint8_t rateCode) {
	switch (rateCode) {
	case 0x06u: return rdna4dml::Link::DpRbr;
	case 0x0au: return rdna4dml::Link::DpHbr;
	case 0x14u: return rdna4dml::Link::DpHbr2;
	case 0x1eu: return rdna4dml::Link::DpHbr3;
	case 0x01u: return rdna4dml::Link::DpUhbr10;
	case 0x04u: return rdna4dml::Link::DpUhbr13_5;
	case 0x02u: return rdna4dml::Link::DpUhbr20;
	default:    return rdna4dml::Link::DpHbr3;
	}
}

inline rdna4dml::Link resolve_dml_link(const HeadStreamSpec &spec, uint8_t *lanesOut) {
	if (!spec.isDp) {
		if (lanesOut) *lanesOut = 0u;
		return spec.isHdmiFrl ? rdna4dml::Link::HdmiFrl : rdna4dml::Link::HdmiTmds;
	}
	const uint8_t lanes = normalize_dp_lanes(spec.dpLanes);
	if (lanesOut) *lanesOut = lanes;
	if (spec.dpLinkRate != 0u) {
		return dp_rate_code_to_dml_link(spec.dpLinkRate);
	}
	const uint8_t effBpc = (spec.bpc == 10u || spec.bpc == 12u) ? spec.bpc : 8u;
	const bool dscValid = (spec.dscSlices == 1u || spec.dscSlices == 2u ||
	                       spec.dscSlices == 4u || spec.dscSlices == 8u) &&
	                      spec.dscBppX16 >= 128u && spec.dscBppX16 <= 256u &&
	                      spec.width >= static_cast<uint32_t>(spec.dscSlices) * 2u &&
	                      (spec.width % spec.dscSlices) == 0u;
	const uint32_t bppX16 = dscValid ? static_cast<uint32_t>(spec.dscBppX16)
	                                 : static_cast<uint32_t>(effBpc) * 48u;
	const uint64_t need = static_cast<uint64_t>(spec.pixelClockKhz) * static_cast<uint64_t>(bppX16);
	static constexpr rdna4dml::Link kOrder[7] = {
		rdna4dml::Link::DpRbr,
		rdna4dml::Link::DpHbr,
		rdna4dml::Link::DpHbr2,
		rdna4dml::Link::DpHbr3,
		rdna4dml::Link::DpUhbr10,
		rdna4dml::Link::DpUhbr13_5,
		rdna4dml::Link::DpUhbr20,
	};
	for (rdna4dml::Link cand : kOrder) {
		if (need <= dp_payload_kbps(cand, lanes) * 16ULL) {
			return cand;
		}
	}
	return rdna4dml::Link::DpUhbr20;
}

inline bool build_dml_stream(const HeadStreamSpec &spec, rdna4dml::Stream *out, uint32_t *failDetailOut = nullptr) {
	auto fail = [&](uint32_t code) -> bool {
		if (failDetailOut) *failDetailOut = code;
		return false;
	};
	if (!out) return fail(1u);
	if (spec.width == 0u || spec.height == 0u ||
	    spec.hTotal <= spec.width || spec.vTotal <= spec.height ||
	    spec.hTotal > 32767u || spec.vTotal > 32767u) {
		return fail(2u);
	}
	if (spec.pixelClockKhz < 25000u || spec.pixelClockKhz > 2500000u) {
		return fail(3u);
	}
	if (static_cast<uint64_t>(spec.hTotal) * 1000ULL >= static_cast<uint64_t>(spec.pixelClockKhz) * 668ULL) {
		return fail(4u);
	}
	const uint32_t hBlank = spec.hTotal - spec.width;
	const uint32_t vBlank = spec.vTotal - spec.height;
	if (hBlank < 2u || vBlank < 2u) return fail(5u);

	uint32_t hFront = spec.hFront;
	uint32_t hSync  = spec.hSync;
	uint32_t vFront = spec.vFront;
	uint32_t vSync  = spec.vSync;

	// Live OTG readback on primary can occasionally have blank_start == total; clamp to
	// minimal valid porch/sync inside the real blanking interval rather than fabricating timing.
	if (spec.isPrimary) {
		if (hFront == 0u || hFront >= hBlank) hFront = (hBlank > 8u) ? 8u : 1u;
		if (hSync == 0u || hSync > hBlank - hFront) hSync = (hBlank - hFront > 8u) ? 8u : (hBlank - hFront);
		if (vFront == 0u || vFront >= vBlank) vFront = (vBlank > 3u) ? 3u : 1u;
		if (vSync == 0u || vSync > vBlank - vFront) vSync = (vBlank - vFront > 5u) ? 5u : (vBlank - vFront);
	}
	if (hFront == 0u || hSync == 0u || hFront >= hBlank || hSync > hBlank - hFront ||
	    vFront == 0u || vSync == 0u || vFront >= vBlank || vSync > vBlank - vFront) {
		return fail(6u);
	}

	uint8_t lanes = 0u;
	const rdna4dml::Link link = resolve_dml_link(spec, &lanes);

	if (spec.srcBytesPerPixel != 0u && spec.srcBytesPerPixel != 4u && spec.srcBytesPerPixel != 8u) {
		return fail(9u);
	}
	if (spec.swizzleMode != 0u && spec.swizzleMode != 3u) {
		return fail(10u);
	}
	if (spec.dccEnable && spec.swizzleMode != 3u) {
		return fail(11u);
	}
	const uint8_t effBpp = (spec.srcBytesPerPixel == 8u) ? 8u : 4u;

	const uint32_t pitch = aligned_pitch_pixels(spec.pitchPixels, spec.width, effBpp, spec.swizzleMode);
	if (pitch < spec.width || pitch > 32768u || (pitch % 32u) != 0u) {
		return fail(7u);
	}

	const bool hasDscReq = (spec.dscSlices != 0u || spec.dscBppX16 != 0u);
	const bool dscValid = (spec.dscSlices == 1u || spec.dscSlices == 2u ||
	                       spec.dscSlices == 4u || spec.dscSlices == 8u) &&
	                      spec.dscBppX16 >= 128u && spec.dscBppX16 <= 256u &&
	                      spec.width >= static_cast<uint32_t>(spec.dscSlices) * 2u &&
	                      (spec.width % spec.dscSlices) == 0u;
	if (hasDscReq && !dscValid) {
		return fail(8u);
	}

	rdna4dml::Stream st {};
	st.hActive = spec.width;
	st.hTotal  = spec.hTotal;
	st.hFront  = hFront;
	st.hSync   = hSync;
	st.vActive = spec.height;
	st.vTotal  = spec.vTotal;
	st.vFront  = vFront;
	st.vSync   = vSync;
	st.pixelKHz = spec.pixelClockKhz;
	st.pitchPixels = pitch;
	st.link = link;
	st.bpc = (spec.bpc == 10u || spec.bpc == 12u) ? spec.bpc : 8u;
	st.lanes = lanes;
	st.dscSlices = dscValid ? spec.dscSlices : 0u;
	st.dscBppX16 = dscValid ? spec.dscBppX16 : 0u;
	st.cursorWidth = (spec.cursorWidth <= 256u) ? spec.cursorWidth : 64u;
	st.srcBytesPerPixel = effBpp;
	st.swizzleMode = spec.swizzleMode;
	st.dccEnable = spec.dccEnable;
	st.outputYCbCr420 = (!spec.isDp && !spec.isHdmiFrl && spec.outputYCbCr420);
	*out = st;
	if (failDetailOut) *failDetailOut = 0u;
	return true;
}

inline uint32_t max_clock_table_khz(const rdna4dml::ClockTable &tbl) {
	uint32_t best = 0u;
	const uint32_t n = (tbl.count <= rdna4dml::kMaxClocks) ? tbl.count : rdna4dml::kMaxClocks;
	for (uint32_t i = 0u; i < n; ++i) {
		if (tbl.kHz[i] > best) best = tbl.kHz[i];
	}
	return best;
}

inline const SolvedHead *find_solved_head(const JointPlan &plan, uint32_t displayId) {
	if (!plan.ok || displayId == 0u) return nullptr;
	const uint32_t n = (plan.headCount <= rdna4dml::kMaxStreams) ? plan.headCount : rdna4dml::kMaxStreams;
	for (uint32_t i = 0u; i < n; ++i) {
		if (plan.heads[i].valid && plan.heads[i].displayId == displayId) {
			return &plan.heads[i];
		}
	}
	return nullptr;
}

inline const rdna4multi::PipeTuple *find_pipe_tuple(const JointPlan &plan, uint32_t displayId) {
	if (!plan.ok || displayId == 0u) return nullptr;
	const uint32_t n = (plan.topoPlan.activeDisplays <= rdna4multi::kMaxDisplays)
	                       ? plan.topoPlan.activeDisplays
	                       : rdna4multi::kMaxDisplays;
	for (uint32_t i = 0u; i < n; ++i) {
		if (plan.topoPlan.heads[i].active && plan.topoPlan.heads[i].displayId == displayId) {
			return &plan.topoPlan.heads[i];
		}
	}
	return nullptr;
}

inline uint32_t secondary_det_total(const JointPlan &plan, uint32_t primaryDisplayId = 1u) {
	if (!plan.ok) return 0u;
	uint32_t total = 0u;
	const uint32_t n = (plan.topoPlan.activeDisplays <= rdna4multi::kMaxDisplays)
	                       ? plan.topoPlan.activeDisplays
	                       : rdna4multi::kMaxDisplays;
	for (uint32_t i = 0u; i < n; ++i) {
		const auto &h = plan.topoPlan.heads[i];
		if (!h.active || h.displayId == primaryDisplayId) continue;
		total += h.detSegsPrimary;
		if (h.odmCombine) total += h.detSegsPartner;
	}
	return total;
}

inline void reset_joint_plan(JointPlan *out) {
	if (!out) return;
	memset(static_cast<void *>(out), 0, sizeof(*out));
	out->topoStatus = rdna4multi::AllocStatus::InvalidArgs;
	out->topoPlan.status = rdna4multi::AllocStatus::InvalidArgs;
	out->topoPlan.totalMallCabWays = rdna4mall::kDoesNotFit;
	for (uint32_t i = 0u; i < rdna4multi::kMaxDisplays; ++i) {
		auto &h = out->topoPlan.heads[i];
		h.otg = rdna4multi::kPipeNone;
		h.hubp = rdna4multi::kPipeNone;
		h.dpp = rdna4multi::kPipeNone;
		h.mpcc = rdna4multi::kPipeNone;
		h.opp = rdna4multi::kPipeNone;
		h.dig = rdna4multi::kPipeNone;
		h.partnerPipe = rdna4multi::kPipeNone;
		h.mallCabWays = rdna4mall::kDoesNotFit;
	}
}

// Run a single joint rdna4dml::solve(count = 1..4) across all active displays plus the
// candidate head, enforcing primary-first non-disruptive arbitration and global CRB/clock
// ceilings before any display hardware register is touched.
// Callers in kernel context must supply heap-allocated scratchInput and scratchResult
// to stay well below the per-frame stack limit.
inline bool plan_joint_multihead(const rdna4dml::Soc &soc,
                                 const HeadStreamSpec *specs,
                                 uint32_t count,
                                 const rdna4multi::AllocatorConfig &allocCfg,
                                 JointPlan *out,
                                 rdna4dml::Input *scratchInput = nullptr,
                                 rdna4dml::Result *scratchResult = nullptr) {
	if (!out) return false;
	reset_joint_plan(out);
	auto failAt = [&](FailStage stage, uint32_t headIdx = 0u, uint32_t detail = 0u) -> bool {
		out->failStage = stage;
		out->failHeadIndex = headIdx;
		out->failDetail = detail;
		return false;
	};
	if (!specs || count == 0u || count > rdna4dml::kMaxStreams) {
		return failAt(FailStage::BadArgs, 0u, count);
	}

#if defined(KERNEL)
	if (!scratchInput || !scratchResult) return failAt(FailStage::BadArgs, 0u, 99u);
	rdna4dml::Input *const dmlIn = scratchInput;
	rdna4dml::Result *const dmlOut = scratchResult;
#else
	rdna4dml::Input *ownedIn = nullptr;
	rdna4dml::Result *ownedOut = nullptr;
	rdna4dml::Input *dmlIn = scratchInput;
	rdna4dml::Result *dmlOut = scratchResult;
	if (!dmlIn) {
		ownedIn = static_cast<rdna4dml::Input *>(std::calloc(1u, sizeof(rdna4dml::Input)));
		dmlIn = ownedIn;
	}
	if (!dmlOut) {
		ownedOut = static_cast<rdna4dml::Result *>(std::calloc(1u, sizeof(rdna4dml::Result)));
		dmlOut = ownedOut;
	}
	struct ScratchCleanup {
		rdna4dml::Input *&inPtr;
		rdna4dml::Result *&outPtr;
		~ScratchCleanup() {
			if (inPtr) std::free(inPtr);
			if (outPtr) std::free(outPtr);
		}
	} cleanup { ownedIn, ownedOut };
	if (!dmlIn || !dmlOut) return failAt(FailStage::Oom);
#endif

	if (&soc == &dmlIn->soc) {
		dmlIn->count = 0u;
		dmlIn->enableFams2 = false;
		dmlIn->enableSubVp = false;
		memset(static_cast<void *>(dmlIn->streams), 0, sizeof(dmlIn->streams));
	} else {
		memset(static_cast<void *>(dmlIn), 0, sizeof(*dmlIn));
		dmlIn->soc = soc;
	}
	memset(static_cast<void *>(dmlOut), 0, sizeof(*dmlOut));
	dmlIn->count = count;
	// Multi-head always disarms FAMS2/SubVP so CRB/MALL and clocks stay deterministic.
	dmlIn->enableFams2 = false;
	dmlIn->enableSubVp = false;

	for (uint32_t i = 0u; i < count; ++i) {
		uint32_t detail = 0u;
		if (!build_dml_stream(specs[i], &dmlIn->streams[i], &detail)) {
			return failAt(FailStage::BuildStream, i, detail);
		}
	}

	if (!rdna4dml::solve(*dmlIn, *dmlOut)) {
		return failAt(FailStage::DmlSolve, 0u, count);
	}
	if (dmlOut->compbufSegments >= rdna4det::kHardwareCrbBudgetSegs) {
		return failAt(FailStage::CompbufLimit, 0u, dmlOut->compbufSegments);
	}

	uint32_t crbSum = dmlOut->compbufSegments;
	rdna4multi::DisplayRequest reqs[rdna4multi::kMaxDisplays] {};
	for (uint32_t i = 0u; i < count; ++i) {
		const auto &sp = specs[i];
		const auto &sr = dmlOut->streams[i];
		if (sr.dppCount == 0u || sr.dppCount > 2u || (sr.odmCount != 1u && sr.odmCount != 2u)) {
			return failAt(FailStage::BadDppOdm, i, (sr.odmCount << 8) | sr.dppCount);
		}
		if (!sr.mainHubpRegs[0].valid || sr.detSegments[0] == 0u) {
			return failAt(FailStage::BadDppOdm, i, sr.detSegments[0]);
		}
		if (sr.dppCount >= 2u && (!sr.mainHubpRegs[1].valid || sr.detSegments[1] == 0u)) {
			return failAt(FailStage::BadDppOdm, i, sr.detSegments[1]);
		}
		// Never disrupt a live single-pipe primary by forcing 2:1 ODM combine mid-session.
		if (sp.isPrimary && !sp.forceOdm2to1 && sr.odmCount > 1u) {
			return failAt(FailStage::PrimaryOdmDisrupt, i, sr.odmCount);
		}

		uint32_t det0 = sr.detSegments[0];
		uint32_t det1 = (sr.dppCount > 1u) ? sr.detSegments[1] : 0u;
		bool useOdm = (sr.odmCount == 2u);
		// Preserve live 2:1 ODM combine pipe ownership or explicit Dual-DSC ODM requirement.
		if (sp.forceOdm2to1 && !useOdm) {
			if (det0 < 2u) return failAt(FailStage::CrbSumExceeded, i, det0);
			useOdm = true;
			det1 = det0 / 2u;
			det0 = det0 - det1;
		}
		crbSum += det0 + (useOdm ? det1 : 0u);
		if (crbSum > rdna4det::kHardwareCrbBudgetSegs) {
			return failAt(FailStage::CrbSumExceeded, i, crbSum);
		}

		auto &r = reqs[i];
		r.active = true;
		r.displayId = sp.displayId ? sp.displayId : (i + 1u);
		r.dig = sp.dig;
		r.hpd = sp.hpd;
		r.preferredOtg = sp.preferredOtg;
		r.preferredPartnerPipe = useOdm ? sp.preferredPartnerPipe : rdna4multi::kPipeNone;
		r.pinnedPrimary = sp.isPrimary;
		r.isDp = sp.isDp;
		r.width = sp.width;
		r.height = sp.height;
		r.hTotal = sp.hTotal;
		r.vTotal = sp.vTotal;
		r.pixelClockKhz = sp.pixelClockKhz;
		r.pitchPixels = aligned_pitch_pixels(sp.pitchPixels, sp.width);
		r.bpc = (sp.bpc == 10u || sp.bpc == 12u) ? sp.bpc : 8u;
		if (sp.dscSlices > 0u && sp.dscBppX16 > 0u) {
			rdna4multi::DisplayRequest dscProbe = r;
			dscProbe.dscEnabled = true;
			dscProbe.dscSlicesH = sp.dscSlices;
			dscProbe.dscBppX16 = sp.dscBppX16;
			if (rdna4multi::validate_dsc_odm_alignment(dscProbe, useOdm, nullptr)) {
				r.dscEnabled = true;
				r.dscSlicesH = sp.dscSlices;
				r.dscBppX16 = sp.dscBppX16;
			}
		}
		r.forceOdm2to1 = useOdm;
		r.hasDmlDet = true;
		r.dmlDetSegs[0] = det0;
		r.dmlDetSegs[1] = useOdm ? det1 : 0u;
		r.dmlSurfaceMallBytes = sr.surfaceMallBytes;
	}

	rdna4multi::AllocatorConfig effCfg = allocCfg;
	effCfg.compbufSegs = dmlOut->compbufSegments;
	const uint32_t socMaxDisp = max_clock_table_khz(soc.dispclk);
	const uint32_t socMaxDpp  = max_clock_table_khz(soc.dppclk);
	if (socMaxDisp > 0u && (effCfg.maxDispClkKhz == 0u || socMaxDisp < effCfg.maxDispClkKhz)) {
		effCfg.maxDispClkKhz = socMaxDisp;
	}
	if (socMaxDpp > 0u &&
	    (effCfg.maxDppClkKhz == 0u ||
	     effCfg.maxDppClkKhz == rdna4multi::kSingleDppDefaultMaxClkKhz ||
	     socMaxDpp < effCfg.maxDppClkKhz)) {
		effCfg.maxDppClkKhz = socMaxDpp;
	}

	const rdna4multi::MultiHeadPlan topo = rdna4multi::allocate_pipes(reqs, count, effCfg);
	out->topoStatus = topo.status;
	if (topo.status != rdna4multi::AllocStatus::Ok || topo.crbPlan.status != rdna4det::kOk) {
		return failAt(FailStage::TopoAlloc, 0u,
		              (static_cast<uint32_t>(topo.crbPlan.status) << 8) |
		                  static_cast<uint32_t>(topo.status));
	}

	// Confirm pinned primary kept its live OTG/partner pipe untouched.
	for (uint32_t i = 0u; i < count; ++i) {
		if (!specs[i].isPrimary) continue;
		const auto &h = topo.heads[i];
		if (specs[i].preferredOtg < rdna4multi::kMaxPipes && h.otg != specs[i].preferredOtg) {
			return failAt(FailStage::PrimaryPinBroken, i, (h.otg << 8) | specs[i].preferredOtg);
		}
		if (specs[i].forceOdm2to1 && specs[i].preferredPartnerPipe < rdna4multi::kMaxPipes &&
		    (!h.odmCombine || h.partnerPipe != specs[i].preferredPartnerPipe)) {
			return failAt(FailStage::PrimaryPinBroken, i,
			              (h.partnerPipe << 8) | specs[i].preferredPartnerPipe);
		}
	}

	out->ok = true;
	out->dmlSolved = true;
	out->disarmFams2 = (count > 1u);
	out->headCount = count;
	out->compbufSegments = dmlOut->compbufSegments;
	out->compbufReservedSpace64B = dmlOut->compbufReservedSpace64B;
	out->dchubRefClkKhz = soc.references.dchubRefKHz ? soc.references.dchubRefKHz : 50000u;
	out->requiredDispClkKhz = topo.requiredDispClkKhz;
	out->requiredDppClkKhz = topo.requiredDppClkKhz;
	out->uclkPstateSupported = dmlOut->uclkPstateSupported;
	out->topoPlan = topo;

	for (uint32_t i = 0u; i < count; ++i) {
		const auto &sr = dmlOut->streams[i];
		auto &sh = out->heads[i];
		sh.valid = true;
		sh.displayId = reqs[i].displayId;
		sh.dppCount = sr.dppCount;
		sh.odmCount = reqs[i].forceOdm2to1 ? 2u : sr.odmCount;
		sh.detSegments[0] = reqs[i].dmlDetSegs[0];
		sh.detSegments[1] = reqs[i].dmlDetSegs[1];
		sh.surfaceMallBytes = sr.surfaceMallBytes;
		sh.hubpRegs[0] = sr.mainHubpRegs[0];
		sh.ttu[0] = sr.lumaTtu[0];
		sh.mcache[0] = sr.mcache[0];
		if (sr.dppCount >= 2u) {
			sh.hubpRegs[1] = sr.mainHubpRegs[1];
			sh.ttu[1] = sr.lumaTtu[1];
			sh.mcache[1] = sr.mcache[1];
		}
		sh.globalSync = sr.globalSync;
		if (!dmlOut->uclkPstateSupported) {
			sh.globalSync.pstateKeepoutStartLines = 0u;
		}
	}
	return true;
}

// Resolve effective peer DCC/swizzle state for a joint multi-head DML solve.
// Even after a sibling modeset invalidates cached DML state, keep dccEnable=true and swizzleMode=3
// whenever a peer DCC request is queued or live HUBP hardware still scans Inline DCC so DML
// reserves distinct MCACHE IDs across all heads.
inline void resolve_peer_dcc_state(bool solvedDcc, bool reqDcc, bool hwHubpDcc,
                                   uint8_t &swizzleMode, bool &dccEnable) {
	if (solvedDcc || reqDcc || hwHubpDcc) {
		dccEnable = true;
		swizzleMode = 3u;
	} else {
		dccEnable = false;
	}
}

// Fail-closed MCACHE ID disjointness check across all DCC-enabled heads in a solved JointPlan.
// DCN 4.01 DML 2.1 allocates MCACHE IDs per plane/surface, so sibling 2:1 ODM pipes scanning the
// same surface legitimately share that plane's MCACHE ID(s); distinct heads/planes must have
// disjoint MCACHE ID sets (0..14; 0xFu is the unused / no-split sentinel).
inline bool dcc_mcaches_disjoint(const JointPlan &plan,
                                 const HeadStreamSpec *specs,
                                 uint32_t specCount) {
	if (!plan.ok || !specs) return false;
	uint32_t usedMask = 0u;
	for (uint32_t i = 0u; i < specCount; ++i) {
		if (!specs[i].dccEnable) continue;
		const SolvedHead *sh = find_solved_head(plan, specs[i].displayId);
		if (!sh || !sh->valid) return false;
		const uint32_t pipes = (sh->dppCount >= 2u) ? 2u : 1u;
		uint32_t headMask = 0u;
		for (uint32_t p = 0u; p < pipes; ++p) {
			if (!sh->mcache[p].valid || sh->mcache[p].mcacheIdFirst >= 15u) return false;
			headMask |= (1u << sh->mcache[p].mcacheIdFirst);
			if (sh->mcache[p].mcacheIdSecond < 15u) {
				headMask |= (1u << sh->mcache[p].mcacheIdSecond);
			}
		}
		if ((usedMask & headMask) != 0u) return false;
		usedMask |= headMask;
	}
	return true;
}

} // namespace rdna4mhdml

#if defined(KERNEL)
namespace rdna4dcn {

// Heap-allocated wrapper around JointPlan to keep XNU kernel thread stacks far below 3 KiB.
rdna4mhdml::JointPlan *allocJointMultiHeadPlan();
void freeJointMultiHeadPlan(rdna4mhdml::JointPlan *plan);

// Solve joint 1..4-head DML 2.1 plan from live ASIC, validated AtomBIOS board table,
// and refreshed DAL 7-domain clocks. All scratch memory is heap-allocated internally.
bool solveMultiHeadDml(GarnetDriver *owner,
                       const rdna4mhdml::HeadStreamSpec *specs,
                       uint32_t count,
                       rdna4mhdml::JointPlan *outPlan);

} // namespace rdna4dcn
#endif
