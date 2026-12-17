// dcn_odm_mst_pure.h: DCN 4.01 dynamic 4-head SST pipe allocator, 2:1 ODM combine
// planner and register programmer, dynamic MALL/CRB budgeting (16-ch/32 MiB,
// 24-ch/48 MiB, and 32-ch/64 MiB), and DP 1.4/2.1 MST sideband topology & VCPI allocator.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "amd/amdgpu_asic.h"
#include "amd/garnet_boot_default_pure.h"
#include "amd/garnet_latch_pure.h"
#include "dcn41_det_pure.h"
#include "dcn41_dml21_bridge.h"
#include "dcn41_hazard_pure.h"
#include "dcn41_mall_pure.h"
#include "dcn41_modeset.h"

namespace rdna4multi {

// ---- DCN 4.01 4-pipe topology and budget constants ----
constexpr uint32_t kMaxPipes                  = 4u;
constexpr uint32_t kMaxDisplays               = 4u;
constexpr uint32_t kMaxDigs                   = 4u;
constexpr uint32_t kPipeNone                  = 0xFFu;
constexpr uint32_t kHardwareCrbBudgetSegs     = rdna4det::kHardwareCrbBudgetSegs; // 21 x 64 KiB = 1344 KiB
constexpr uint32_t kCrbSegmentKiB             = 64u;
constexpr uint32_t kMinDetSegsPerPipe         = rdna4det::kDisp2DetSegs;          // 3 x 64 KiB = 192 KiB
constexpr uint32_t kDefaultCompbufSegs        = 4u;                                // 256 KiB baseline
constexpr uint32_t kSingleDppMaxWidth         = rdna4modeset::kDcn41MaxSliceWidth; // 5120 px
constexpr uint32_t kSingleDscMaxSlicesH       = 4u;
constexpr uint32_t kOdm2to1MaxDscSlicesH      = 8u;
constexpr uint32_t kSingleDppDefaultMaxClkKhz = 1150000u; // Conservative default when SMU table absent

// ---- Verified DCN 4.01 register offsets (dcn41_allow_ranges.h) ----
// Segment 2 (BASE_IDX 2, default 0x34c0)
constexpr uint32_t kSeg2Hubp0Cntl             = 0x05f4u; // HUBP0_DCHUBP_CNTL (stride 0x00dc)
constexpr uint32_t kSeg2HubpStride            = 0x00dcu;
constexpr uint32_t kSeg2Dscl0RecoutSize       = 0x0d1fu; // DSCL0_RECOUT_SIZE (stride 0x016b)
constexpr uint32_t kSeg2Dscl0MpcSize          = 0x0d20u; // DSCL0_MPC_SIZE    (stride 0x016b)
constexpr uint32_t kSeg2DppStride             = 0x016bu;
constexpr uint32_t kSeg2OppPipe0Control       = 0x188cu; // OPP_PIPE0_OPP_PIPE_CONTROL (stride 0x005a)
constexpr uint32_t kSeg2OppStride             = 0x005au;
constexpr uint32_t kSeg2Optc0InGlobal         = 0x1acau; // ODM0_OPTC_INPUT_GLOBAL_CONTROL (stride 0x10)
constexpr uint32_t kSeg2Optc0DataSrcSel       = 0x1acbu; // ODM0_OPTC_DATA_SOURCE_SELECT
constexpr uint32_t kSeg2Optc0DataFmt          = 0x1accu; // ODM0_OPTC_DATA_FORMAT_CONTROL
constexpr uint32_t kSeg2Optc0BytesPerPx       = 0x1acdu; // ODM0_OPTC_BYTES_PER_PIXEL
constexpr uint32_t kSeg2Optc0WidthCtrl        = 0x1aceu; // ODM0_OPTC_WIDTH_CONTROL
constexpr uint32_t kSeg2Optc0InClkCtrl        = 0x1ad0u; // ODM0_OPTC_INPUT_CLOCK_CONTROL
constexpr uint32_t kSeg2Optc0MemCfg           = 0x1ad1u; // ODM0_OPTC_MEMORY_CONFIG
constexpr uint32_t kSeg2OdmStride             = 0x0010u;
constexpr uint32_t kSeg2Otg0HTimingCntl       = 0x1b2eu; // OTG0_OTG_H_TIMING_CNTL (stride 0x80)
constexpr uint32_t kSeg2Otg0Control           = 0x1b43u; // OTG0_OTG_CONTROL
constexpr uint32_t kSeg2Otg0MasterLock        = 0x1b89u; // OTG0_OTG_MASTER_UPDATE_LOCK
constexpr uint32_t kSeg2Otg0GlobalCtrl2       = 0x1b90u; // OTG0_OTG_GLOBAL_CONTROL2
constexpr uint32_t kSeg2OtgStride             = 0x0080u;
constexpr uint32_t kSeg2OdmMemPwrCtrl2Hazard  = rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2;

// Segment 3 (BASE_IDX 3, default 0x9000)
constexpr uint32_t kSeg3Mpcc0TopSel           = 0x0000u; // MPCC0_MPCC_TOP_SEL (stride 0x15)
constexpr uint32_t kSeg3Mpcc0BotSel           = 0x0001u; // MPCC0_MPCC_BOT_SEL
constexpr uint32_t kSeg3Mpcc0OppId            = 0x0002u; // MPCC0_MPCC_OPP_ID
constexpr uint32_t kSeg3Mpcc0UpdateLockSel    = 0x0005u; // MPCC0_MPCC_UPDATE_LOCK_SEL
constexpr uint32_t kSeg3Mpcc0Status           = 0x000eu; // MPCC0_MPCC_STATUS
constexpr uint32_t kSeg3MpccStride            = 0x0015u;
constexpr uint32_t kSeg3MpcOut0Mux            = 0x02f2u; // MPC_OUT0_MUX (stride 0x04)
constexpr uint32_t kSeg3MpcOutStride          = 0x0004u;

// Register field encodings
constexpr uint32_t kOptcNumSeg1               = 0u; // 1:1 ODM bypass
constexpr uint32_t kOptcNumSeg2               = 1u; // 2:1 ODM combine
constexpr uint32_t kOptcSegSrcNone            = 0xFu;
constexpr uint32_t kOtgHDivMode1Px            = 0u; // 1 pixel/clock (bypass)
constexpr uint32_t kOtgHDivMode2Px            = 1u; // 2 pixels/clock (2:1 ODM combine)
constexpr uint32_t kOtgHDivModeMask           = 0x00000003u;
constexpr uint32_t kOtgHDivModeManualBit      = rdna4modeset::kOtgHDivModeManualBit;
constexpr uint32_t kOtgLockSelShift           = 25u;
constexpr uint32_t kOtgLockSelMask            = 0x0E000000u;
constexpr uint32_t kHubpVtgSelShift           = 4u;
constexpr uint32_t kHubpVtgSelMask            = 0x000000F0u;
constexpr uint32_t kMpccSrcNone               = 0x0000000Fu;
constexpr uint32_t kMpcOutMuxRateCtrlDisable  = 0x00004100u;
constexpr uint32_t kMpcOutMuxOff              = 0x0000400Fu;
constexpr uint32_t kOppPipeClockEnBit         = 0x00000001u;

// ---- Boot-arg latches (garnet-odm=1 explicit force; garnet-mst default ON, =0 disables) ----
using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

inline bool odm_boot_enabled(bool present, uint32_t value) { return present && value == 1u; }
inline uint32_t odm_latch_value(bool present, uint32_t value) {
	return odm_boot_enabled(present, value) ? kLatchOn : kLatchOff;
}
inline bool odm_latch_is_on(uint32_t latch) { return latch == kLatchOn; }

inline bool mst_boot_enabled(bool present, uint32_t value) {
	return garnetboot::on_unless_zero(present, value);
}
inline uint32_t mst_latch_value(bool present, uint32_t value) {
	return mst_boot_enabled(present, value) ? kLatchOn : kLatchOff;
}
inline bool mst_latch_is_on(uint32_t latch) { return latch == kLatchOn; }

// ---- Dynamic ASIC / MALL profile (Navi 44 16-ch/32 MiB & Navi 48 32-ch/64 MiB) ----
struct MallProfile {
	amdgpu::AsicId asic { amdgpu::AsicId::Unknown };
	uint32_t vramChannels { 0u };
	uint32_t displayMallChannels { 0u };
	uint32_t physicalMallMiB { 0u };
	uint32_t displayMallBudgetMiB { 0u };
	uint64_t displayMallBudgetBytes { 0u };
	uint32_t numPipes { kMaxPipes };
	uint32_t crbSegments { kHardwareCrbBudgetSegs };
	bool valid { false };
};

// Decode fallback UMC channel count strictly from verified PCI device/revision IDs
// when live SMU/DAL UMC channel telemetry is unavailable. Fails closed (returns 0)
// for unrecognized SKUs rather than guessing 32 channels / 64 MiB.
inline uint32_t fallback_umc_channels(amdgpu::AsicId asic, uint16_t pciDeviceId, uint8_t pciRevId) {
	if (asic == amdgpu::AsicId::Navi48) {
		if (pciDeviceId == 0x7550u) {
			if (pciRevId == 0xC2u) return 24u; // RX 9070 GRE: 192-bit / 24 UMC ch / 48 MiB MALL
			if (pciRevId == 0xC0u || pciRevId == 0xC3u) return 32u; // RX 9070 XT / RX 9070
			return 0u;
		}
		if (pciDeviceId == 0x7551u) return 32u; // AI PRO R9700 / R9700S
		return 0u;
	}
	if (asic == amdgpu::AsicId::Navi44 && pciDeviceId == 0x7590u) {
		return 16u; // RX 9060 / XT / LP: 128-bit / 16 UMC ch / 32 MiB MALL
	}
	return 0u;
}

inline MallProfile query_mall_profile(amdgpu::AsicId asic, uint32_t vramBiosChannels) {
	MallProfile p {};
	const auto *info = amdgpu::asic_by_id(asic);
	if (!info || vramBiosChannels < 2u) return p;

	const uint64_t physBytes = rdna4mall::physical_bytes(asic, vramBiosChannels);
	uint64_t budgetBytes = rdna4mall::display_budget(asic, vramBiosChannels);
	if (budgetBytes > physBytes) budgetBytes = physBytes;
	if (budgetBytes == 0u || physBytes == 0u) return p;

	p.asic = asic;
	p.vramChannels = vramBiosChannels;
	p.physicalMallMiB = static_cast<uint32_t>(physBytes >> 20);
	p.displayMallBudgetBytes = budgetBytes;
	p.displayMallBudgetMiB = static_cast<uint32_t>(budgetBytes >> 20);
	p.displayMallChannels = static_cast<uint32_t>(budgetBytes >> 22);
	p.numPipes = kMaxPipes;
	p.crbSegments = kHardwareCrbBudgetSegs;
	p.valid = true;
	return p;
}

// ---- Dynamic 4-head SST / 2:1 ODM combine / MST pipe allocator ----

enum class AllocStatus : uint32_t {
	Ok = 0u,
	InvalidArgs,
	InvalidMode,
	InsufficientPipes,
	OdmRequiredButDisabled,
	MstRequiredButDisabled,
	DscSliceMisaligned,
	DigConflict,
	CrbBudgetExceeded,
	ClockExceeded,
};

inline const char *alloc_status_name(AllocStatus st) {
	switch (st) {
		case AllocStatus::Ok:                     return "ok";
		case AllocStatus::InvalidArgs:            return "invalid-args";
		case AllocStatus::InvalidMode:            return "invalid-mode";
		case AllocStatus::InsufficientPipes:      return "insufficient-pipes";
		case AllocStatus::OdmRequiredButDisabled: return "odm-disabled";
		case AllocStatus::MstRequiredButDisabled: return "mst-disabled";
		case AllocStatus::DscSliceMisaligned:     return "dsc-slice-misaligned";
		case AllocStatus::DigConflict:            return "dig-conflict";
		case AllocStatus::CrbBudgetExceeded:      return "crb-budget-exceeded";
		case AllocStatus::ClockExceeded:          return "clock-exceeded";
	}
	return "unknown";
}

struct DisplayRequest {
	bool active { false };
	uint32_t displayId { 0u };
	uint32_t dig { kPipeNone };          // Physical DIG/link index 0..3, or kPipeNone for auto
	uint32_t hpd { 0u };
	uint32_t preferredOtg { kPipeNone }; // Preferred OTG/pipe (e.g. console primary OTG0)
	uint32_t preferredPartnerPipe { kPipeNone }; // Optional live 2:1 ODM partner pipe to preserve
	bool pinnedPrimary { false };        // Keep preferredOtg if valid and free
	bool isDp { true };
	bool isMst { false };                // Stream carried over DP MST parent DIG
	uint8_t mstVcpi { 0u };              // Assigned VCPI 1..63 when isMst
	uint32_t width { 0u };
	uint32_t height { 0u };
	uint32_t hTotal { 0u };
	uint32_t vTotal { 0u };
	uint32_t pixelClockKhz { 0u };
	uint32_t pitchPixels { 0u };         // 0 defaults to 64-px aligned width
	uint8_t bpc { 8u };                  // 8, 10, or 12
	bool dscEnabled { false };
	uint8_t dscSlicesH { 0u };           // Total horizontal DSC slices (0, 1, 2, 4, or 8)
	uint16_t dscBppX16 { 0u };           // Target compressed bpp * 16 when dscEnabled
	bool forceOdm2to1 { false };         // Explicit ODM 2:1 request (e.g. from DML2.1)
	bool hasDmlDet { false };
	uint32_t dmlDetSegs[2] { 0u, 0u };   // Solved DET segments per pipe (pipe 0, optional ODM partner)
	uint32_t dmlSurfaceMallBytes { 0u };
};

struct AllocatorConfig {
	uint32_t maxDispClkKhz { 0u };       // 0 = skip upper DISPCLK check
	uint32_t maxDppClkKhz { kSingleDppDefaultMaxClkKhz };
	bool allowOdmCombine { false };      // Gated by garnet-odm=1 (default OFF)
	bool allowMst { false };             // Gated by garnet-mst (default ON; garnet-mst=0 disables)
	uint32_t compbufSegs { kDefaultCompbufSegs };
	MallProfile mall {};
};

struct PipeTuple {
	bool active { false };
	uint32_t displayId { 0u };
	uint32_t otg { kPipeNone };
	uint32_t hubp { kPipeNone };
	uint32_t dpp { kPipeNone };
	uint32_t mpcc { kPipeNone };
	uint32_t opp { kPipeNone };
	uint32_t dig { kPipeNone };
	bool isMst { false };
	uint8_t mstVcpi { 0u };
	bool odmCombine { false };
	uint32_t partnerPipe { kPipeNone };  // Secondary HUBP/DPP/MPCC/OPP/DSC index in 2:1 ODM combine
	uint32_t segmentWidth { 0u };        // Active pixel width per OPP segment (width or width/2)
	uint8_t dscSlicesPerOpp { 0u };      // DSC slices per OPP engine
	uint32_t detSegsPrimary { 0u };
	uint32_t detSegsPartner { 0u };
	uint32_t needDispClkKhz { 0u };
	uint32_t needDppClkKhz { 0u };
	uint64_t surfaceMallBytes { 0u };
	uint8_t mallCabWays { rdna4mall::kDoesNotFit };
	bool fitsMall { false };
};

struct MultiHeadPlan {
	AllocStatus status { AllocStatus::InvalidArgs };
	uint32_t activeDisplays { 0u };
	uint32_t totalPipesUsed { 0u };
	uint32_t usedPipeMask { 0u };
	uint32_t usedOtgMask { 0u };
	uint32_t usedDigMask { 0u };
	uint32_t requiredDispClkKhz { 0u };
	uint32_t requiredDppClkKhz { 0u };
	uint64_t totalSurfaceMallBytes { 0u };
	uint8_t totalMallCabWays { rdna4mall::kDoesNotFit };
	bool allFitMall { false };
	rdna4det::CrbPlan crbPlan {};
	PipeTuple heads[kMaxDisplays] {};
};

inline uint32_t ceil_div_u32(uint64_t num, uint64_t den) {
	return den ? static_cast<uint32_t>((num + den - 1ULL) / den) : 0u;
}

// Resolve a clock ceiling from explicit caller override -> live DPM level table -> fallback.
inline uint32_t resolve_max_clock_khz(uint32_t explicitKhz,
                                      const uint32_t *levelsKhz,
                                      uint32_t levelCount,
                                      uint32_t fallbackKhz) {
	if (explicitKhz != 0u) return explicitKhz;
	uint32_t best = 0u;
	if (levelsKhz && levelCount > 0u) {
		for (uint32_t i = 0u; i < levelCount; ++i) {
			if (levelsKhz[i] > best) best = levelsKhz[i];
		}
	}
	return best ? best : fallbackKhz;
}

inline uint32_t required_single_dpp_clk_khz(uint32_t pixelClockKhz) {
	return ceil_div_u32(static_cast<uint64_t>(pixelClockKhz) * 103ULL, 100ULL);
}

inline uint32_t required_disp_clk_khz(uint32_t pixelClockKhz, bool odm2to1) {
	// 2:1 ODM combine delivers 2 pixels per DISPCLK cycle across the OPTC/OTG boundary.
	const uint64_t effPclk = odm2to1 ? ((static_cast<uint64_t>(pixelClockKhz) + 1ULL) / 2ULL)
	                                 : static_cast<uint64_t>(pixelClockKhz);
	return ceil_div_u32(effPclk * 105ULL, 100ULL);
}

// Determine whether a display request requires 2:1 ODM combine on DCN 4.01.
inline bool needs_odm_combine(const DisplayRequest &req, uint32_t maxDppClkKhz) {
	if (!req.active) return false;
	if (req.forceOdm2to1) return true;
	if (req.width > kSingleDppMaxWidth) return true;
	if (req.dscEnabled && req.dscSlicesH > kSingleDscMaxSlicesH) return true;
	const uint32_t effMaxDpp = maxDppClkKhz ? maxDppClkKhz : kSingleDppDefaultMaxClkKhz;
	return required_single_dpp_clk_khz(req.pixelClockKhz) > effMaxDpp;
}

// Validate DSC slice split alignment for 1:1 or 2:1 ODM combine.
inline bool validate_dsc_odm_alignment(const DisplayRequest &req, bool odm2to1, uint8_t *slicesPerOppOut) {
	if (slicesPerOppOut) *slicesPerOppOut = 0u;
	if (!req.dscEnabled) return true;
	const uint32_t slices = req.dscSlicesH;
	if (slices == 0u || req.width == 0u || (req.width % slices) != 0u) return false;
	if (!odm2to1) {
		if (slices != 1u && slices != 2u && slices != 4u) return false;
		if ((req.width / slices) > kSingleDppMaxWidth) return false;
		if (slicesPerOppOut) *slicesPerOppOut = static_cast<uint8_t>(slices);
		return true;
	}
	// 2:1 ODM combine: total horizontal slices must split evenly across the 2 OPPs/DSCCs,
	// with 1, 2, or 4 slices per OPP (total 2, 4, or 8 slices) and even segment width.
	if ((req.width & 1u) != 0u) return false;
	if (slices != 2u && slices != 4u && slices != kOdm2to1MaxDscSlicesH) return false;
	const uint32_t perOpp = slices / 2u;
	if (perOpp == 0u || perOpp > kSingleDscMaxSlicesH) return false;
	if (((req.width / 2u) % perOpp) != 0u) return false;
	if ((req.width / slices) > kSingleDppMaxWidth) return false;
	if (slicesPerOppOut) *slicesPerOppOut = static_cast<uint8_t>(perOpp);
	return true;
}

inline uint64_t estimate_surface_bytes(const DisplayRequest &req) {
	if (req.dmlSurfaceMallBytes != 0u) return req.dmlSurfaceMallBytes;
	const uint32_t pitch = req.pitchPixels ? req.pitchPixels : ((req.width + 63u) & ~63u);
	return static_cast<uint64_t>(pitch) * static_cast<uint64_t>(req.height) * 4ULL;
}

// Populate DisplayRequests from an rdna4dml::Result (DML2.1 integration helper).
inline bool apply_dml21_result(const rdna4dml::Result &dml,
                               DisplayRequest requests[kMaxDisplays],
                               uint32_t count,
                               AllocatorConfig *cfg) {
	if (!cfg || count == 0u || count > kMaxDisplays) return false;
	if (dml.compbufSegments >= kHardwareCrbBudgetSegs) return false;
	cfg->compbufSegs = dml.compbufSegments;
	for (uint32_t i = 0u; i < count; ++i) {
		if (!requests[i].active) return false;
		const auto &sr = dml.streams[i];
		if (sr.odmCount != 1u && sr.odmCount != 2u) return false;
		if (sr.dppCount == 0u || sr.dppCount > 2u) return false;
		requests[i].forceOdm2to1 = (sr.odmCount == 2u);
		requests[i].hasDmlDet = true;
		requests[i].dmlDetSegs[0] = sr.detSegments[0];
		requests[i].dmlDetSegs[1] = (sr.dppCount > 1u) ? sr.detSegments[1] : 0u;
		requests[i].dmlSurfaceMallBytes = sr.surfaceMallBytes;
	}
	return true;
}

// General 1/2/3/4-head dynamic pipe allocator for DCN 4.01 (4 pipes, 21 CRB segments).
// Assigns (OTG, HUBP, DPP, MPCC, OPP, DIG) + optional 2:1 ODM partner pipe, validates
// clock/DSC/CRB/DET budgets, and computes per-head & aggregate MALL way budgets.
inline MultiHeadPlan allocate_pipes(const DisplayRequest requests[kMaxDisplays],
                                    uint32_t requestCount,
                                    const AllocatorConfig &cfg) {
	MultiHeadPlan plan {};
	if (!requests || requestCount == 0u || requestCount > kMaxDisplays) {
		plan.status = AllocStatus::InvalidArgs;
		return plan;
	}
	if (cfg.compbufSegs >= kHardwareCrbBudgetSegs) {
		plan.status = AllocStatus::CrbBudgetExceeded;
		return plan;
	}

	uint32_t activeIndices[kMaxDisplays] {};
	uint32_t activeCount = 0u;
	for (uint32_t i = 0u; i < requestCount; ++i) {
		if (!requests[i].active) continue;
		const auto &r = requests[i];
		if (r.width == 0u || r.height == 0u || r.pixelClockKhz == 0u ||
		    (r.hTotal != 0u && r.hTotal <= r.width) ||
		    (r.vTotal != 0u && r.vTotal <= r.height) ||
		    (r.bpc != 8u && r.bpc != 10u && r.bpc != 12u)) {
			plan.status = AllocStatus::InvalidMode;
			return plan;
		}
		if (r.isMst && !cfg.allowMst) {
			plan.status = AllocStatus::MstRequiredButDisabled;
			return plan;
		}
		if (r.isMst && !r.isDp) {
			plan.status = AllocStatus::InvalidMode;
			return plan;
		}
		if (r.dig != kPipeNone && r.dig >= kMaxDigs) {
			plan.status = AllocStatus::InvalidArgs;
			return plan;
		}
		if (r.preferredOtg != kPipeNone && r.preferredOtg >= kMaxPipes) {
			plan.status = AllocStatus::InvalidArgs;
			return plan;
		}
		if (r.preferredPartnerPipe != kPipeNone && r.preferredPartnerPipe >= kMaxPipes) {
			plan.status = AllocStatus::InvalidArgs;
			return plan;
		}
		activeIndices[activeCount++] = i;
	}
	if (activeCount == 0u) {
		plan.status = AllocStatus::InvalidArgs;
		return plan;
	}

	// Ordering: pinned primary first, then 2:1 ODM displays, then remaining heads.
	bool needOdm[kMaxDisplays] {};
	uint8_t slicesPerOpp[kMaxDisplays] {};
	uint32_t totalPipesNeeded = 0u;
	for (uint32_t idx = 0u; idx < activeCount; ++idx) {
		const uint32_t i = activeIndices[idx];
		const auto &r = requests[i];
		const bool odm = needs_odm_combine(r, cfg.maxDppClkKhz);
		if (odm && !cfg.allowOdmCombine) {
			plan.status = AllocStatus::OdmRequiredButDisabled;
			return plan;
		}
		if (odm && (r.width & 1u) != 0u) {
			plan.status = AllocStatus::InvalidMode;
			return plan;
		}
		if (!validate_dsc_odm_alignment(r, odm, &slicesPerOpp[i])) {
			plan.status = AllocStatus::DscSliceMisaligned;
			return plan;
		}
		const uint32_t needDisp = required_disp_clk_khz(r.pixelClockKhz, odm);
		const uint32_t needDpp  = odm ? required_single_dpp_clk_khz((r.pixelClockKhz + 1u) / 2u)
		                              : required_single_dpp_clk_khz(r.pixelClockKhz);
		if (cfg.maxDispClkKhz != 0u && needDisp > cfg.maxDispClkKhz) {
			plan.status = AllocStatus::ClockExceeded;
			return plan;
		}
		if (cfg.maxDppClkKhz != 0u && needDpp > cfg.maxDppClkKhz) {
			plan.status = AllocStatus::ClockExceeded;
			return plan;
		}
		needOdm[i] = odm;
		totalPipesNeeded += odm ? 2u : 1u;
	}
	if (totalPipesNeeded > kMaxPipes) {
		plan.status = AllocStatus::InsufficientPipes;
		return plan;
	}

	uint32_t usedPipeMask = 0u;
	uint32_t usedSstDigMask = 0u;
	uint32_t usedMstDigMask = 0u;
	auto allocFreePipe = [&](uint32_t preferred) -> uint32_t {
		if (preferred < kMaxPipes && (usedPipeMask & (1u << preferred)) == 0u) {
			usedPipeMask |= (1u << preferred);
			return preferred;
		}
		for (uint32_t p = 0u; p < kMaxPipes; ++p) {
			if ((usedPipeMask & (1u << p)) == 0u) {
				usedPipeMask |= (1u << p);
				return p;
			}
		}
		return kPipeNone;
	};
	auto allocDig = [&](const DisplayRequest &r) -> uint32_t {
		if (r.isMst) {
			// Multiple MST streams share their parent physical DP DIG, but cannot collide with an SST DIG.
			if (r.dig != kPipeNone) {
				if ((usedSstDigMask & (1u << r.dig)) != 0u) return kPipeNone;
				usedMstDigMask |= (1u << r.dig);
				return r.dig;
			}
			// Auto-select an existing MST DIG or a free DIG.
			for (uint32_t d = 0u; d < kMaxDigs; ++d) {
				if ((usedMstDigMask & (1u << d)) != 0u) return d;
			}
			for (uint32_t d = 0u; d < kMaxDigs; ++d) {
				if ((usedSstDigMask & (1u << d)) == 0u) {
					usedMstDigMask |= (1u << d);
					return d;
				}
			}
			return kPipeNone;
		}
		// SST: each active display owns a unique physical DIG.
		if (r.dig != kPipeNone) {
			if (((usedSstDigMask | usedMstDigMask) & (1u << r.dig)) != 0u) return kPipeNone;
			usedSstDigMask |= (1u << r.dig);
			return r.dig;
		}
		for (uint32_t d = 0u; d < kMaxDigs; ++d) {
			if (((usedSstDigMask | usedMstDigMask) & (1u << d)) == 0u) {
				usedSstDigMask |= (1u << d);
				return d;
			}
		}
		return kPipeNone;
	};

	// Pass 1: allocate pinned primary display(s) first, then ODM displays, then standard displays.
	uint32_t order[kMaxDisplays] {};
	uint32_t orderCount = 0u;
	for (uint32_t pass = 0u; pass < 3u; ++pass) {
		for (uint32_t idx = 0u; idx < activeCount; ++idx) {
			const uint32_t i = activeIndices[idx];
			const bool isPin = requests[i].pinnedPrimary;
			const bool isOdm = needOdm[i];
			const bool match = (pass == 0u) ? isPin : (pass == 1u) ? (!isPin && isOdm) : (!isPin && !isOdm);
			if (match) order[orderCount++] = i;
		}
	}

	uint32_t modeDetSegs[kMaxPipes] {};
	bool anyMissingDmlDet = false;
	for (uint32_t k = 0u; k < orderCount; ++k) {
		const uint32_t i = order[k];
		const auto &r = requests[i];
		const bool odm = needOdm[i];
		const uint32_t dig = allocDig(r);
		if (dig == kPipeNone) {
			plan.status = AllocStatus::DigConflict;
			return plan;
		}
		const uint32_t p0 = allocFreePipe(r.preferredOtg);
		if (p0 == kPipeNone) {
			plan.status = AllocStatus::InsufficientPipes;
			return plan;
		}
		uint32_t p1 = kPipeNone;
		if (odm) {
			// Preserve an explicit live partner pipe when requested; otherwise prefer adjacent (p0 ^ 1).
			const uint32_t wantPartner =
			    (r.preferredPartnerPipe < kMaxPipes)
			        ? r.preferredPartnerPipe
			        : (((p0 ^ 1u) < kMaxPipes) ? (p0 ^ 1u) : kPipeNone);
			p1 = allocFreePipe(wantPartner);
			if (p1 == kPipeNone ||
			    (r.pinnedPrimary && r.preferredPartnerPipe < kMaxPipes && p1 != r.preferredPartnerPipe)) {
				plan.status = AllocStatus::InsufficientPipes;
				return plan;
			}
		}

		PipeTuple &h = plan.heads[i];
		h.active = true;
		h.displayId = r.displayId;
		h.otg = p0;
		h.hubp = p0;
		h.dpp = p0;
		h.mpcc = p0;
		h.opp = p0;
		h.dig = dig;
		h.isMst = r.isMst;
		h.mstVcpi = r.mstVcpi;
		h.odmCombine = odm;
		h.partnerPipe = p1;
		h.segmentWidth = odm ? (r.width / 2u) : r.width;
		h.dscSlicesPerOpp = slicesPerOpp[i];
		h.needDispClkKhz = required_disp_clk_khz(r.pixelClockKhz, odm);
		h.needDppClkKhz = odm ? required_single_dpp_clk_khz((r.pixelClockKhz + 1u) / 2u)
		                      : required_single_dpp_clk_khz(r.pixelClockKhz);
		if (h.needDispClkKhz > plan.requiredDispClkKhz) plan.requiredDispClkKhz = h.needDispClkKhz;
		if (h.needDppClkKhz > plan.requiredDppClkKhz) plan.requiredDppClkKhz = h.needDppClkKhz;

		plan.usedOtgMask |= (1u << p0);
		plan.usedDigMask |= (1u << dig);

		if (r.hasDmlDet) {
			if (r.dmlDetSegs[0] == 0u || (odm && r.dmlDetSegs[1] == 0u)) {
				plan.status = AllocStatus::CrbBudgetExceeded;
				return plan;
			}
			modeDetSegs[p0] = r.dmlDetSegs[0];
			if (odm) modeDetSegs[p1] = r.dmlDetSegs[1];
		} else {
			anyMissingDmlDet = true;
		}
	}

	// Compute CRB/DET distribution across all allocated pipes (<= 21 segments total).
	const uint32_t availForDet = kHardwareCrbBudgetSegs - cfg.compbufSegs;
	if (anyMissingDmlDet) {
		uint32_t dmlFixed = 0u;
		uint32_t unfixedPipes = 0u;
		for (uint32_t p = 0u; p < kMaxPipes; ++p) {
			if ((usedPipeMask & (1u << p)) == 0u) continue;
			if (modeDetSegs[p] != 0u) dmlFixed += modeDetSegs[p];
			else ++unfixedPipes;
		}
		if (dmlFixed + unfixedPipes * kMinDetSegsPerPipe > availForDet) {
			plan.status = AllocStatus::CrbBudgetExceeded;
			return plan;
		}
		const uint32_t rem = availForDet - dmlFixed;
		const uint32_t basePerPipe = rem / unfixedPipes;
		uint32_t extra = rem % unfixedPipes;
		for (uint32_t p = 0u; p < kMaxPipes; ++p) {
			if ((usedPipeMask & (1u << p)) == 0u || modeDetSegs[p] != 0u) continue;
			modeDetSegs[p] = basePerPipe + (extra > 0u ? 1u : 0u);
			if (extra > 0u) --extra;
		}
	}

	plan.crbPlan = rdna4det::plan_crb_distribution(usedPipeMask, cfg.compbufSegs, modeDetSegs, false);
	if (plan.crbPlan.status != rdna4det::kOk) {
		plan.status = AllocStatus::CrbBudgetExceeded;
		return plan;
	}

	// Populate per-head DET segments and MALL CAB ways dynamically from cfg.mall.
	uint64_t totalMallBytes = 0u;
	bool allFit = cfg.mall.valid;
	for (uint32_t idx = 0u; idx < activeCount; ++idx) {
		const uint32_t i = activeIndices[idx];
		PipeTuple &h = plan.heads[i];
		h.detSegsPrimary = plan.crbPlan.detSegs[h.hubp];
		h.detSegsPartner = h.odmCombine ? plan.crbPlan.detSegs[h.partnerPipe] : 0u;
		h.surfaceMallBytes = estimate_surface_bytes(requests[i]);
		if (totalMallBytes <= UINT64_MAX - h.surfaceMallBytes) {
			totalMallBytes += h.surfaceMallBytes;
		} else {
			totalMallBytes = UINT64_MAX;
		}
		if (cfg.mall.valid) {
			h.mallCabWays = rdna4mall::cab_ways(cfg.mall.displayMallBudgetBytes, h.surfaceMallBytes, 0u);
			h.fitsMall = (h.mallCabWays != rdna4mall::kDoesNotFit);
			allFit = allFit && h.fitsMall;
		}
	}

	plan.activeDisplays = activeCount;
	plan.totalPipesUsed = totalPipesNeeded;
	plan.usedPipeMask = usedPipeMask;
	plan.totalSurfaceMallBytes = totalMallBytes;
	if (cfg.mall.valid) {
		plan.totalMallCabWays = rdna4mall::cab_ways(cfg.mall.displayMallBudgetBytes, totalMallBytes, 0u);
		plan.allFitMall = allFit && (plan.totalMallCabWays != rdna4mall::kDoesNotFit);
	}
	plan.status = AllocStatus::Ok;
	return plan;
}

// ---- 2:1 ODM Combine DCN 4.01 register programming ----

struct OdmCombineRegs {
	bool valid { false };
	bool enableCombine { false };
	uint32_t otg { 0u };
	uint32_t primaryPipe { 0u };
	uint32_t partnerPipe { kPipeNone };
	uint32_t optcDataSourceSelect { 0u };
	uint32_t optcWidthControl { 0u };
	uint32_t optcMemoryConfig { 0u };
	uint32_t otgHTimingCntl { 0u };
	uint32_t dsclSplitSize { 0u }; // (vActive << 16) | segmentWidth
	uint32_t mpcc0TopSel { 0u };
	uint32_t mpcc0BotSel { kMpccSrcNone };
	uint32_t mpcc0OppId { 0u };
	uint32_t mpcc0LockSel { 0u };
	uint32_t mpcOut0Mux { 0u };
	uint32_t mpcc1TopSel { kMpccSrcNone };
	uint32_t mpcc1BotSel { kMpccSrcNone };
	uint32_t mpcc1OppId { kMpccSrcNone };
	uint32_t mpcc1LockSel { kMpccSrcNone };
	uint32_t mpcOut1Mux { kMpcOutMuxOff };
	uint32_t dscSlicesPerOpp { 0u };
};

// Compute exact DCN 4.01 2:1 ODM combine (or 1:1 bypass) register values.
// When DSC is active, optcSegmentBytes is (slicesPerOpp * sliceChunkSize); when uncompressed,
// OPTC_WIDTH_CONTROL holds hActive / 2 (segmentWidth).
inline OdmCombineRegs compute_odm_combine_regs(uint32_t otg,
                                               uint32_t primaryPipe,
                                               uint32_t partnerPipe,
                                               uint32_t hActive,
                                               uint32_t vActive,
                                               bool enableCombine,
                                               bool dscEnabled = false,
                                               uint32_t dscSlicesTotal = 0u,
                                               uint32_t dscSliceChunkBytes = 0u) {
	OdmCombineRegs r {};
	if (otg >= kMaxPipes || primaryPipe >= kMaxPipes || hActive == 0u || vActive == 0u ||
	    hActive > 0x3FFFu || vActive > 0x3FFFu) {
		return r;
	}
	if (enableCombine) {
		if (partnerPipe >= kMaxPipes || partnerPipe == primaryPipe || (hActive & 1u) != 0u) return r;
		if (dscEnabled) {
			if (dscSlicesTotal < 2u || (dscSlicesTotal & 1u) != 0u ||
			    (dscSlicesTotal / 2u) > kSingleDscMaxSlicesH || (hActive % dscSlicesTotal) != 0u ||
			    dscSliceChunkBytes == 0u) {
				return r;
			}
		}
		const uint32_t segWidth = hActive / 2u;
		const uint32_t slicesPerOpp = dscEnabled ? (dscSlicesTotal / 2u) : 0u;
		const uint32_t sliceWidthPx = dscEnabled ? (hActive / dscSlicesTotal) : 0u;
		if (segWidth == 0u || segWidth > 0x1FFFu) return r;

		r.enableCombine = true;
		r.otg = otg;
		r.primaryPipe = primaryPipe;
		r.partnerPipe = partnerPipe;
		r.optcDataSourceSelect = kOptcNumSeg2 |
		                         ((primaryPipe & 0xFu) << 16) |
		                         ((partnerPipe & 0xFu) << 20) |
		                         (kOptcSegSrcNone << 24) |
		                         (kOptcSegSrcNone << 28);
		r.optcWidthControl = rdna4modeset::optcWidthControlValue(segWidth, dscEnabled, sliceWidthPx);
		r.optcMemoryConfig = rdna4modeset::odmMemoryConfigMask(primaryPipe, partnerPipe, true, hActive);
		r.otgHTimingCntl = kOtgHDivMode2Px;
		r.dsclSplitSize = ((vActive & 0xFFFFu) << 16) | (segWidth & 0xFFFFu);

		r.mpcc0TopSel = primaryPipe;
		r.mpcc0BotSel = kMpccSrcNone;
		r.mpcc0OppId = primaryPipe;
		r.mpcc0LockSel = otg;
		r.mpcOut0Mux = kMpcOutMuxRateCtrlDisable | (primaryPipe & 0xFu);

		r.mpcc1TopSel = partnerPipe;
		r.mpcc1BotSel = kMpccSrcNone;
		r.mpcc1OppId = partnerPipe;
		r.mpcc1LockSel = otg;
		r.mpcOut1Mux = kMpcOutMuxRateCtrlDisable | (partnerPipe & 0xFu);
		r.dscSlicesPerOpp = slicesPerOpp;
		r.valid = true;
		return r;
	}

	// 1:1 ODM bypass configuration.
	if (dscEnabled && (dscSlicesTotal == 0u || dscSlicesTotal > kSingleDscMaxSlicesH ||
	                   (hActive % dscSlicesTotal) != 0u || dscSliceChunkBytes == 0u)) {
		return r;
	}
	const uint32_t sliceWidthPx = dscEnabled ? (hActive / dscSlicesTotal) : 0u;
	if (hActive > 0x1FFFu) return r;

	r.enableCombine = false;
	r.otg = otg;
	r.primaryPipe = primaryPipe;
	r.partnerPipe = partnerPipe;
	r.optcDataSourceSelect = kOptcNumSeg1 |
	                         ((primaryPipe & 0xFu) << 16) |
	                         (kOptcSegSrcNone << 20) |
	                         (kOptcSegSrcNone << 24) |
	                         (kOptcSegSrcNone << 28);
	r.optcWidthControl = rdna4modeset::optcWidthControlValue(hActive, dscEnabled, sliceWidthPx);
	r.optcMemoryConfig = 0u;
	r.otgHTimingCntl = kOtgHDivMode1Px;
	r.dsclSplitSize = ((vActive & 0xFFFFu) << 16) | (hActive & 0xFFFFu);
	r.mpcc0TopSel = primaryPipe;
	r.mpcc0BotSel = kMpccSrcNone;
	r.mpcc0OppId = primaryPipe;
	r.mpcc0LockSel = otg;
	r.mpcOut0Mux = kMpcOutMuxRateCtrlDisable | (primaryPipe & 0xFu);
	r.dscSlicesPerOpp = dscEnabled ? dscSlicesTotal : 0u;
	r.valid = true;
	return r;
}

struct OdmHw {
	void *cookie { nullptr };
	uint32_t (*rdSeg)(void *cookie, uint32_t segIdx, uint32_t off) { nullptr };
	bool (*wrSeg)(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) { nullptr };
	void (*delayUs)(void *cookie, uint32_t us) { nullptr };
};

inline bool safe_wr_seg(const OdmHw &hw, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (!hw.wrSeg) return false;
	if (segIdx == 2u && off == kSeg2OdmMemPwrCtrl2Hazard) return false; // Navi 44 hard deny
	return hw.wrSeg(hw.cookie, segIdx, off, val);
}

// Program DCN 4.01 2:1 ODM combine (or restore 1:1 bypass) atomically under OTG master update lock.
// Fails closed and restores previous OPTC/OTG_H_TIMING registers on any write error.
inline bool program_odm_combine(const OdmHw &hw, const OdmCombineRegs &regs) {
	if (!hw.rdSeg || !hw.wrSeg || !regs.valid || regs.otg >= kMaxPipes ||
	    regs.primaryPipe >= kMaxPipes) {
		return false;
	}
	if (regs.enableCombine && (regs.partnerPipe >= kMaxPipes || regs.partnerPipe == regs.primaryPipe)) {
		return false;
	}

	const uint32_t odmOff = regs.otg * kSeg2OdmStride;
	const uint32_t otgOff = regs.otg * kSeg2OtgStride;

	// Save prior OPTC & OTG_H_TIMING_CNTL for rollback on I/O failure.
	const uint32_t prevSrc = hw.rdSeg(hw.cookie, 2u, kSeg2Optc0DataSrcSel + odmOff);
	const uint32_t prevWid = hw.rdSeg(hw.cookie, 2u, kSeg2Optc0WidthCtrl + odmOff);
	const uint32_t prevMem = hw.rdSeg(hw.cookie, 2u, kSeg2Optc0MemCfg + odmOff);
	const uint32_t prevDiv = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + otgOff);
	const uint32_t prevG2  = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0GlobalCtrl2 + otgOff);
	if (prevSrc == 0xFFFFFFFFu || prevWid == 0xFFFFFFFFu || prevMem == 0xFFFFFFFFu ||
	    prevDiv == 0xFFFFFFFFu || prevG2 == 0xFFFFFFFFu) {
		return false;
	}

	// Lock OTG master update lock (optc3_lock pattern).
	const uint32_t lockSel = (prevG2 & ~kOtgLockSelMask) | ((regs.otg & 7u) << kOtgLockSelShift);
	if (!safe_wr_seg(hw, 2u, kSeg2Otg0GlobalCtrl2 + otgOff, lockSel)) return false;
	if (!safe_wr_seg(hw, 2u, kSeg2Otg0MasterLock + otgOff, 1u)) return false;

	bool ok = true;
	const uint32_t p0 = regs.primaryPipe;
	const uint32_t m0 = p0 * kSeg3MpccStride;
	const uint32_t d0 = p0 * kSeg2DppStride;

	// Program primary MPCC/MPC_OUT/DSCL split geometry.
	ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0TopSel + m0, regs.mpcc0TopSel);
	ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0BotSel + m0, regs.mpcc0BotSel);
	ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0OppId + m0, regs.mpcc0OppId);
	ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0UpdateLockSel + m0, regs.mpcc0LockSel);
	ok &= safe_wr_seg(hw, 3u, kSeg3MpcOut0Mux + p0 * kSeg3MpcOutStride, regs.mpcOut0Mux);
	ok &= safe_wr_seg(hw, 2u, kSeg2Dscl0RecoutSize + d0, regs.dsclSplitSize);
	ok &= safe_wr_seg(hw, 2u, kSeg2Dscl0MpcSize + d0, regs.dsclSplitSize);

	if (regs.enableCombine) {
		const uint32_t p1 = regs.partnerPipe;
		const uint32_t m1 = p1 * kSeg3MpccStride;
		const uint32_t d1 = p1 * kSeg2DppStride;
		const uint32_t h1 = p1 * kSeg2HubpStride;
		const uint32_t opp1 = p1 * kSeg2OppStride;

		// Bind partner HUBP to the master OTG's VTG and enable partner OPP pipe clock.
		const uint32_t hubp1 = hw.rdSeg(hw.cookie, 2u, kSeg2Hubp0Cntl + h1);
		if (hubp1 == 0xFFFFFFFFu) {
			ok = false;
		} else {
			const uint32_t nextHubp1 = (hubp1 & ~kHubpVtgSelMask) | ((regs.otg & 0xFu) << kHubpVtgSelShift);
			ok &= safe_wr_seg(hw, 2u, kSeg2Hubp0Cntl + h1, nextHubp1);
		}
		const uint32_t opp1Ctl = hw.rdSeg(hw.cookie, 2u, kSeg2OppPipe0Control + opp1);
		if (opp1Ctl == 0xFFFFFFFFu) {
			ok = false;
		} else {
			ok &= safe_wr_seg(hw, 2u, kSeg2OppPipe0Control + opp1, opp1Ctl | kOppPipeClockEnBit);
		}
		ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0TopSel + m1, regs.mpcc1TopSel);
		ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0BotSel + m1, regs.mpcc1BotSel);
		ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0OppId + m1, regs.mpcc1OppId);
		ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0UpdateLockSel + m1, regs.mpcc1LockSel);
		ok &= safe_wr_seg(hw, 3u, kSeg3MpcOut0Mux + p1 * kSeg3MpcOutStride, regs.mpcOut1Mux);
		ok &= safe_wr_seg(hw, 2u, kSeg2Dscl0RecoutSize + d1, regs.dsclSplitSize);
		ok &= safe_wr_seg(hw, 2u, kSeg2Dscl0MpcSize + d1, regs.dsclSplitSize);
	} else if (regs.partnerPipe < kMaxPipes && regs.partnerPipe != p0) {
		// Cleanly detach partner MPCC/MPC_OUT when returning to 1:1 bypass.
		const uint32_t p1 = regs.partnerPipe;
		const uint32_t m1 = p1 * kSeg3MpccStride;
		ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0TopSel + m1, kMpccSrcNone);
		ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0BotSel + m1, kMpccSrcNone);
		ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0OppId + m1, kMpccSrcNone);
		ok &= safe_wr_seg(hw, 3u, kSeg3Mpcc0UpdateLockSel + m1, kMpccSrcNone);
		ok &= safe_wr_seg(hw, 3u, kSeg3MpcOut0Mux + p1 * kSeg3MpcOutStride, kMpcOutMuxOff);
	}

	// Program OPTC memory selection, segment width, data source select, and OTG_H_TIMING_CNTL.
	ok &= safe_wr_seg(hw, 2u, kSeg2Optc0MemCfg + odmOff, regs.optcMemoryConfig);
	ok &= safe_wr_seg(hw, 2u, kSeg2Optc0WidthCtrl + odmOff, regs.optcWidthControl);
	ok &= safe_wr_seg(hw, 2u, kSeg2Optc0DataSrcSel + odmOff, regs.optcDataSourceSelect);
	const uint32_t nextDiv = (prevDiv & ~kOtgHDivModeMask) | (regs.otgHTimingCntl & kOtgHDivModeMask);
	ok &= safe_wr_seg(hw, 2u, kSeg2Otg0HTimingCntl + otgOff, nextDiv);

	if (!ok) {
		(void)safe_wr_seg(hw, 2u, kSeg2Optc0MemCfg + odmOff, prevMem);
		(void)safe_wr_seg(hw, 2u, kSeg2Optc0WidthCtrl + odmOff, prevWid);
		(void)safe_wr_seg(hw, 2u, kSeg2Optc0DataSrcSel + odmOff, prevSrc);
		(void)safe_wr_seg(hw, 2u, kSeg2Otg0HTimingCntl + otgOff, prevDiv);
	}

	// Always release OTG master update lock.
	(void)safe_wr_seg(hw, 2u, kSeg2Otg0MasterLock + otgOff, 0u);
	return ok;
}

// ---- DP 1.4 / 2.1 MST Sideband Topology & VCPI Payload Allocator ----
namespace mst {

// DPCD registers (VESA DP 1.4a / 2.1)
constexpr uint32_t kDpcdMstmCap                    = 0x00021u;
constexpr uint32_t kDpcdMstmCtrl                   = 0x00111u;
constexpr uint32_t kDpcdPayloadAllocateSet         = 0x001C0u;
constexpr uint32_t kDpcdPayloadAllocateStartSlot   = 0x001C1u;
constexpr uint32_t kDpcdPayloadAllocateSlotCount   = 0x001C2u;
constexpr uint32_t kDpcdPayloadTableUpdateStatus   = 0x002C0u;
constexpr uint32_t kDpcdDownReqBase                = 0x01000u;
constexpr uint32_t kDpcdUpRepBase                  = 0x01200u;
constexpr uint32_t kDpcdDownRepBase                = 0x01400u;
constexpr uint32_t kDpcdUpReqBase                  = 0x01600u;

constexpr uint8_t  kMstmCapMstBit                  = 0x01u;
constexpr uint8_t  kMstmCapSingleStreamSidebandBit = 0x02u;
constexpr uint8_t  kMstmCtrlMstEnBit               = 0x01u;
constexpr uint8_t  kMstmCtrlUpReqEnBit             = 0x02u;
constexpr uint8_t  kMstmCtrlUpstreamIsSrcBit       = 0x04u;
constexpr uint8_t  kPayloadTableUpdatedBit         = 0x01u;
constexpr uint8_t  kPayloadActHandledBit           = 0x02u;

// Sideband message request IDs
constexpr uint8_t  kSidebandLinkAddress            = 0x01u;
constexpr uint8_t  kSidebandEnumPathResources      = 0x10u;
constexpr uint8_t  kSidebandClearPayloadIdTable    = 0x14u;
constexpr uint8_t  kSidebandAllocatePayload        = 0x20u;

// MTP payload constants: 64 slots total, slot 0 is MTP header, slots 1..63 carry VC payloads.
constexpr uint32_t kMtpTotalSlots                  = 64u;
constexpr uint32_t kMaxTimeSlots                   = 63u;
constexpr uint32_t kMaxTopologyPorts               = 16u;
constexpr uint32_t kMaxVcpiStreams                 = kMaxPipes; // 4 streams match 4-pipe DCN 4.01
constexpr uint64_t kPbnUnitKbps                    = 6750ULL;   // 1 PBN = 54/64 MB/s = 6750 kbps

enum class MstStatus : uint32_t {
	Ok = 0u,
	Disabled,
	InvalidArgs,
	MalformedReply,
	NakReply,
	PortBusy,
	TableFull,
	Oversubscribed,
	NotFound,
};

struct MstmCaps {
	bool mstCapable { false };
	bool singleStreamSideband { false };
};

inline MstmCaps parse_mstm_cap(uint8_t mstmCapByte) {
	MstmCaps c {};
	c.mstCapable = (mstmCapByte & kMstmCapMstBit) != 0u;
	c.singleStreamSideband = (mstmCapByte & kMstmCapSingleStreamSidebandBit) != 0u;
	return c;
}

inline uint8_t build_mstm_ctrl(bool mstEnable, bool upReqEnable, bool upstreamIsSrc) {
	uint8_t v = 0u;
	if (mstEnable) v |= kMstmCtrlMstEnBit;
	if (upReqEnable) v |= kMstmCtrlUpReqEnBit;
	if (upstreamIsSrc) v |= kMstmCtrlUpstreamIsSrcBit;
	return v;
}

enum class PeerDeviceType : uint8_t {
	None             = 0u,
	SourceOrBranch   = 1u,
	BranchDevice     = 2u,
	SstSink          = 3u,
	DpToLegacyConv   = 4u,
	DpToWirelessConv = 5u,
};

struct LinkAddressPort {
	bool inputPort { false };
	PeerDeviceType peerType { PeerDeviceType::None };
	uint8_t portNumber { 0u };
	bool mcs { false };
	bool ddps { false };
	bool legacyPlugStatus { false };
	uint8_t dpcdRev { 0u };
	uint8_t peerGuid[16] {};
	uint8_t numSdpStreams { 0u };
	uint8_t numSdpStreamSinks { 0u };
};

struct LinkAddressReply {
	MstStatus status { MstStatus::MalformedReply };
	uint8_t nakReason { 0u };
	uint8_t nakData { 0u };
	uint8_t guid[16] {};
	uint8_t numPorts { 0u };
	uint8_t connectedOutputCount { 0u };
	LinkAddressPort ports[kMaxTopologyPorts] {};
};

// Parse a VESA DP 1.4/2.1 LINK_ADDRESS sideband reply message body.
inline LinkAddressReply parse_link_address_reply(const uint8_t *msg, size_t len) {
	LinkAddressReply r {};
	if (!msg || len < 1u) return r;

	const bool isNak = (msg[0] & 0x80u) != 0u;
	const uint8_t reqId = static_cast<uint8_t>(msg[0] & 0x7Fu);
	if (reqId != kSidebandLinkAddress) return r;

	if (isNak) {
		if (len < 19u) return r; // 1B header + 16B GUID + 1B reason + 1B nak_data
		memcpy(r.guid, msg + 1u, 16u);
		r.nakReason = msg[17];
		r.nakData = msg[18];
		r.status = MstStatus::NakReply;
		return r;
	}

	// ACK: 1B header + 16B GUID + 1B numPorts
	if (len < 18u) return r;
	memcpy(r.guid, msg + 1u, 16u);
	const uint8_t numPorts = static_cast<uint8_t>(msg[17] & 0x0Fu);
	if (numPorts > kMaxTopologyPorts) return r;

	size_t pos = 18u;
	for (uint8_t i = 0u; i < numPorts; ++i) {
		if (pos + 2u > len) return r;
		LinkAddressPort &p = r.ports[i];
		const uint8_t b0 = msg[pos];
		const uint8_t b1 = msg[pos + 1u];
		pos += 2u;

		p.inputPort = (b0 & 0x80u) != 0u;
		p.peerType = static_cast<PeerDeviceType>((b0 >> 4) & 0x07u);
		p.portNumber = static_cast<uint8_t>(b0 & 0x0Fu);
		p.mcs = (b1 & 0x80u) != 0u;
		p.ddps = (b1 & 0x40u) != 0u;
		if (!p.inputPort) {
			p.legacyPlugStatus = (b1 & 0x20u) != 0u;
			if (pos + 18u > len) return r; // 1B dpcdRev + 16B peerGuid + 1B sdp counts
			p.dpcdRev = msg[pos];
			memcpy(p.peerGuid, msg + pos + 1u, 16u);
			p.numSdpStreams = static_cast<uint8_t>((msg[pos + 17u] >> 4) & 0x0Fu);
			p.numSdpStreamSinks = static_cast<uint8_t>(msg[pos + 17u] & 0x0Fu);
			pos += 18u;
			if (p.ddps && p.peerType != PeerDeviceType::None) {
				++r.connectedOutputCount;
			}
		}
	}

	r.numPorts = numPorts;
	r.status = MstStatus::Ok;
	return r;
}

// Pure-integer PBN calculation matching VESA DP 1.4a/2.1 & drm_dp_calc_pbn_mode:
//   bppX16 = 3*bpc*16 (uncompressed RGB) or compressed DSC bpp*16.
//   Includes 0.6% clock-tolerance overhead (1006/1000) rounded up to integer PBN.
//   1 PBN = 54/64 MB/s = 6750 kbps.
inline uint32_t calc_pbn_from_bpp_x16(uint32_t pixelClockKhz, uint32_t bppX16) {
	if (pixelClockKhz == 0u || bppX16 == 0u) return 0u;
	// Ceiling of (pixelClockKhz * bppX16 * 1006) / (16 * 6750 * 1000).
	// Simplify 1006 / 1000 -> 503 / 500 to avoid 64-bit overflow at high clocks:
	// den = 16 * 6750 * 500 = 54,000,000.
	constexpr uint64_t kDen = 54000000ULL;
	const uint64_t prod = static_cast<uint64_t>(pixelClockKhz) * static_cast<uint64_t>(bppX16);
	if (prod > (UINT64_MAX - kDen) / 503ULL) return 0u;
	const uint64_t pbn = (prod * 503ULL + kDen - 1ULL) / kDen;
	return (pbn > 0xFFFFu) ? 0xFFFFu : static_cast<uint32_t>(pbn);
}

inline uint32_t calc_pbn_uncompressed_rgb(uint32_t pixelClockKhz, uint8_t bpc) {
	if (bpc != 6u && bpc != 8u && bpc != 10u && bpc != 12u) return 0u;
	return calc_pbn_from_bpp_x16(pixelClockKhz, static_cast<uint32_t>(bpc) * 48u);
}

// Effective payload bandwidth of a DP 1.4 (8b/10b) or DP 2.1 (128b/132b) link in kbps.
inline uint64_t link_payload_kbps(uint32_t linkRateKbpsPerLane,
                                  uint8_t lanes,
                                  bool is128b132b,
                                  bool fecEnabled) {
	if (lanes != 1u && lanes != 2u && lanes != 4u) return 0ULL;
	const uint64_t rawKbps = static_cast<uint64_t>(linkRateKbpsPerLane) * static_cast<uint64_t>(lanes);
	if (rawKbps == 0ULL) return 0ULL;
	if (is128b132b) {
		// DP 2.1 UHBR10/13.5/20: 128b/132b channel coding (FEC integrated in link framing).
		return (rawKbps * 128ULL) / 132ULL;
	}
	uint64_t eff = (rawKbps * 8ULL) / 10ULL;
	if (fecEnabled) {
		eff = (eff * 97ULL) / 100ULL;
	}
	return eff;
}

// Compute number of MTP timeslots (out of 63 usable payload slots) needed for `pbn`.
// Returns 0 on invalid link parameters; may return > 63 when oversubscribed.
inline uint32_t calc_timeslots_for_pbn(uint32_t pbn,
                                       uint32_t linkRateKbpsPerLane,
                                       uint8_t lanes,
                                       bool is128b132b,
                                       bool fecEnabled) {
	if (pbn == 0u) return 0u;
	const uint64_t capKbps = link_payload_kbps(linkRateKbpsPerLane, lanes, is128b132b, fecEnabled);
	if (capKbps == 0ULL) return 0u;
	// Required kbps = pbn * 6750; slots = ceil(pbn * 6750 * 64 / capKbps).
	const uint64_t num = static_cast<uint64_t>(pbn) * kPbnUnitKbps * kMtpTotalSlots;
	const uint64_t slots = (num + capKbps - 1ULL) / capKbps;
	return (slots > 0xFFFFu) ? 0xFFFFu : static_cast<uint32_t>(slots);
}

struct VcpiEntry {
	bool active { false };
	uint8_t vcpi { 0u };       // 1..63
	uint8_t portNumber { 0u }; // Sink port number on branch
	uint8_t startSlot { 0u };  // 1..63
	uint8_t slotCount { 0u };  // 1..63
	uint32_t pbn { 0u };
};

struct VcpiTable {
	bool mstEnabled { false };
	uint32_t linkRateKbpsPerLane { 0u };
	uint8_t lanes { 0u };
	bool is128b132b { false };
	bool fecEnabled { false };
	uint8_t usedSlots { 0u };
	uint8_t nextVcpi { 1u };
	VcpiEntry entries[kMaxVcpiStreams] {};

	void init(uint32_t rateKbpsPerLane, uint8_t laneCount, bool coding128b132b,
	          bool fec, bool enableMst) {
		*this = VcpiTable {};
		mstEnabled = enableMst;
		linkRateKbpsPerLane = rateKbpsPerLane;
		lanes = laneCount;
		is128b132b = coding128b132b;
		fecEnabled = fec;
		nextVcpi = 1u;
	}

	uint8_t remaining_slots() const {
		return (usedSlots <= kMaxTimeSlots) ? static_cast<uint8_t>(kMaxTimeSlots - usedSlots) : 0u;
	}

	uint32_t active_count() const {
		uint32_t n = 0u;
		for (uint32_t i = 0u; i < kMaxVcpiStreams; ++i) {
			if (entries[i].active) ++n;
		}
		return n;
	}

	// Allocate a VCPI and contiguous MTP timeslots [startSlot .. startSlot+slotCount-1] inside 1..63.
	// Strictly fail-closed on oversubscription, disabled MST, or duplicate port.
	MstStatus allocate(uint8_t portNumber, uint32_t pbn, VcpiEntry *outEntry = nullptr) {
		if (!mstEnabled) return MstStatus::Disabled;
		if (pbn == 0u) return MstStatus::InvalidArgs;

		uint32_t freeIdx = kMaxVcpiStreams;
		for (uint32_t i = 0u; i < kMaxVcpiStreams; ++i) {
			if (entries[i].active) {
				if (entries[i].portNumber == portNumber) return MstStatus::PortBusy;
			} else if (freeIdx == kMaxVcpiStreams) {
				freeIdx = i;
			}
		}
		if (freeIdx == kMaxVcpiStreams) return MstStatus::TableFull;

		const uint32_t needSlots = calc_timeslots_for_pbn(pbn, linkRateKbpsPerLane, lanes,
		                                                  is128b132b, fecEnabled);
		if (needSlots == 0u) return MstStatus::InvalidArgs;
		if (needSlots > kMaxTimeSlots || static_cast<uint32_t>(usedSlots) + needSlots > kMaxTimeSlots) {
			return MstStatus::Oversubscribed;
		}

		// Pick lowest unused VCPI ID in 1..63.
		uint8_t assignedVcpi = 0u;
		for (uint32_t attempt = 0u; attempt < kMaxTimeSlots; ++attempt) {
			const uint8_t cand = static_cast<uint8_t>(((nextVcpi - 1u + attempt) % kMaxTimeSlots) + 1u);
			bool inUse = false;
			for (uint32_t i = 0u; i < kMaxVcpiStreams; ++i) {
				if (entries[i].active && entries[i].vcpi == cand) {
					inUse = true;
					break;
				}
			}
			if (!inUse) {
				assignedVcpi = cand;
				nextVcpi = static_cast<uint8_t>((cand % kMaxTimeSlots) + 1u);
				break;
			}
		}
		if (assignedVcpi == 0u) return MstStatus::TableFull;

		VcpiEntry &e = entries[freeIdx];
		e.active = true;
		e.vcpi = assignedVcpi;
		e.portNumber = portNumber;
		e.startSlot = static_cast<uint8_t>(1u + usedSlots);
		e.slotCount = static_cast<uint8_t>(needSlots);
		e.pbn = pbn;
		usedSlots = static_cast<uint8_t>(usedSlots + needSlots);
		if (outEntry) *outEntry = e;
		return MstStatus::Ok;
	}

	// Release a VCPI stream and compact all later timeslots downward per VESA DP MST rules.
	MstStatus release(uint8_t vcpi) {
		if (!mstEnabled) return MstStatus::Disabled;
		if (vcpi == 0u || vcpi > kMaxTimeSlots) return MstStatus::InvalidArgs;
		uint32_t found = kMaxVcpiStreams;
		for (uint32_t i = 0u; i < kMaxVcpiStreams; ++i) {
			if (entries[i].active && entries[i].vcpi == vcpi) {
				found = i;
				break;
			}
		}
		if (found == kMaxVcpiStreams) return MstStatus::NotFound;

		const uint8_t removedStart = entries[found].startSlot;
		const uint8_t removedCount = entries[found].slotCount;
		entries[found] = VcpiEntry {};
		for (uint32_t i = 0u; i < kMaxVcpiStreams; ++i) {
			if (entries[i].active && entries[i].startSlot > removedStart) {
				entries[i].startSlot = static_cast<uint8_t>(entries[i].startSlot - removedCount);
			}
		}
		usedSlots = (usedSlots >= removedCount) ? static_cast<uint8_t>(usedSlots - removedCount) : 0u;
		return MstStatus::Ok;
	}

	void clear() {
		for (uint32_t i = 0u; i < kMaxVcpiStreams; ++i) entries[i] = VcpiEntry {};
		usedSlots = 0u;
		nextVcpi = 1u;
	}
};

// Encode DPCD 0x001C0..0x001C2 (PAYLOAD_ALLOCATE_SET / START_TIME_SLOT / TIME_SLOT_COUNT).
inline bool build_payload_allocate_dpcd(uint8_t vcpi, uint8_t startSlot, uint8_t slotCount,
                                        uint8_t out[3]) {
	if (!out || vcpi > kMaxTimeSlots) return false;
	if (vcpi != 0u) {
		if (startSlot == 0u || slotCount == 0u ||
		    static_cast<uint32_t>(startSlot) + static_cast<uint32_t>(slotCount) - 1u > kMaxTimeSlots) {
			return false;
		}
	}
	out[0] = vcpi & 0x3Fu;
	out[1] = startSlot & 0x3Fu;
	out[2] = slotCount & 0x3Fu;
	return true;
}

inline void build_clear_payload_table_dpcd(uint8_t out[3]) {
	if (!out) return;
	out[0] = 0x00u;
	out[1] = 0x00u;
	out[2] = static_cast<uint8_t>(kMaxTimeSlots); // 0x3F clears slots 1..63
}

} // namespace mst

} // namespace rdna4multi
