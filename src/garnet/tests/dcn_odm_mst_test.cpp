// dcn_odm_mst_test.cpp: Host tests for DCN 4.01 dynamic 4-head SST pipe allocator,
// 2:1 ODM combine planner/register programmer, 16-ch/32 MiB & 32-ch/64 MiB MALL/DET
// budgets, and DP 1.4/2.1 MST sideband topology & VCPI timeslot allocator.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>

#include "dcn41_allow_ranges.h"
#include "dcn_odm_mst_pure.h"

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

struct FakeOdmHw {
	std::map<uint32_t, uint32_t> regs;
	std::vector<uint32_t> writtenAbs;
	uint32_t failOnWriteNum { 0u }; // 1-based write index to fail, 0 = never fail
	uint32_t writeCount { 0u };
	bool sawHazard { false };
	bool sawDisallowed { false };

	static uint32_t segBase(uint32_t segIdx) {
		return (segIdx < 5u) ? dcn41_allow_expected_segs[segIdx] : 0xFFFFFFFFu;
	}

	static uint32_t rd(void *c, uint32_t segIdx, uint32_t off) {
		auto *s = static_cast<FakeOdmHw *>(c);
		const uint32_t absDw = segBase(segIdx) + off;
		if (absDw == 0x000052efu) s->sawHazard = true;
		auto it = s->regs.find(absDw);
		return (it != s->regs.end()) ? it->second : 0u;
	}

	static bool wr(void *c, uint32_t segIdx, uint32_t off, uint32_t val) {
		auto *s = static_cast<FakeOdmHw *>(c);
		const uint32_t absDw = segBase(segIdx) + off;
		if (absDw == 0x000052efu) {
			s->sawHazard = true;
			return false;
		}
		if (!abs_in_allowlist(absDw)) {
			s->sawDisallowed = true;
			return false;
		}
		++s->writeCount;
		if (s->failOnWriteNum != 0u && s->writeCount == s->failOnWriteNum) {
			return false;
		}
		s->writtenAbs.push_back(absDw);
		s->regs[absDw] = val;
		return true;
	}

	static void delay(void *, uint32_t) {}

	rdna4multi::OdmHw iface() {
		return { this, rd, wr, delay };
	}
};

rdna4multi::DisplayRequest make_sst_req(uint32_t id, uint32_t dig, uint32_t w, uint32_t h,
                                        uint32_t pclkKhz, bool pinned = false, uint32_t prefOtg = rdna4multi::kPipeNone) {
	rdna4multi::DisplayRequest r {};
	r.active = true;
	r.displayId = id;
	r.dig = dig;
	r.preferredOtg = prefOtg;
	r.pinnedPrimary = pinned;
	r.isDp = true;
	r.width = w;
	r.height = h;
	r.hTotal = w + 160u;
	r.vTotal = h + 45u;
	r.pixelClockKhz = pclkKhz;
	r.bpc = 8u;
	return r;
}

void test_boot_latches_and_mall_profiles() {
	expect(!rdna4multi::odm_boot_enabled(false, 0u), "garnet-odm default OFF when absent");
	expect(!rdna4multi::odm_boot_enabled(true, 0u), "garnet-odm=0 stays OFF");
	expect(rdna4multi::odm_boot_enabled(true, 1u), "garnet-odm=1 enables ODM");
	expect(rdna4multi::mst_boot_enabled(false, 0u), "garnet-mst default ON when absent");
	expect(!rdna4multi::mst_boot_enabled(true, 0u), "garnet-mst=0 disables MST");
	expect(rdna4multi::mst_boot_enabled(true, 1u), "garnet-mst=1 keeps MST enabled");
	expect(rdna4multi::odm_latch_is_on(rdna4multi::odm_latch_value(true, 1u)), "odm latch ON");
	expect(!rdna4multi::odm_latch_is_on(rdna4multi::odm_latch_value(false, 1u)), "odm latch OFF when absent");
	expect(rdna4multi::mst_latch_is_on(rdna4multi::mst_latch_value(false, 0u)), "mst latch ON when absent");
	expect(!rdna4multi::mst_latch_is_on(rdna4multi::mst_latch_value(true, 0u)), "mst latch OFF on =0");
	expect(rdna4multi::mst_latch_is_on(rdna4multi::mst_latch_value(true, 1u)), "mst latch ON");

	// Navi 44: 16-ch VRAM -> 32 MiB MALL (8 display MALL channels)
	const auto n44 = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi44, 16u);
	expect(n44.valid, "Navi 44 16-ch MALL profile valid");
	expect(n44.physicalMallMiB == 32u, "Navi 44 physical MALL == 32 MiB");
	expect(n44.displayMallBudgetMiB == 32u, "Navi 44 display MALL budget == 32 MiB");
	expect(n44.displayMallChannels == 8u, "Navi 44 display MALL channels == 8");
	expect(n44.numPipes == 4u && n44.crbSegments == 21u, "Navi 44 has 4 pipes and 21 CRB segs");

	// Navi 48: 32-ch VRAM -> 64 MiB MALL (16 display MALL channels)
	const auto n48 = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, 32u);
	expect(n48.valid, "Navi 48 32-ch MALL profile valid");
	expect(n48.physicalMallMiB == 64u, "Navi 48 physical MALL == 64 MiB");
	expect(n48.displayMallBudgetMiB == 64u, "Navi 48 display MALL budget == 64 MiB");
	expect(n48.displayMallChannels == 16u, "Navi 48 display MALL channels == 16");

	// Navi 48 RX 9070 GRE (0x7550 rev 0xC2): 24 UMC channels -> 48 MiB physical MALL (never 64 MiB!)
	const auto n48Gre = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, 24u);
	expect(n48Gre.valid, "RX 9070 GRE 24-ch MALL profile valid");
	expect(n48Gre.physicalMallMiB == 48u, "RX 9070 GRE physical MALL == 48 MiB (not 64 MiB)");
	expect(n48Gre.displayMallBudgetMiB == 32u && n48Gre.displayMallBudgetMiB <= n48Gre.physicalMallMiB,
	       "RX 9070 GRE display MALL budget == 32 MiB (power-of-2 within 48 MiB physical MALL)");
	expect(n48Gre.displayMallChannels == 8u, "RX 9070 GRE display MALL channels == 8");
	expect(rdna4multi::fallback_umc_channels(amdgpu::AsicId::Navi48, 0x7550u, 0xC2u) == 24u,
	       "Navi 48 0x7550 rev 0xC2 (RX 9070 GRE) decodes to 24 UMC channels");
	expect(rdna4multi::fallback_umc_channels(amdgpu::AsicId::Navi48, 0x7550u, 0xC0u) == 32u &&
	       rdna4multi::fallback_umc_channels(amdgpu::AsicId::Navi48, 0x7551u, 0xC0u) == 32u &&
	       rdna4multi::fallback_umc_channels(amdgpu::AsicId::Navi44, 0x7590u, 0xC0u) == 16u,
	       "known Navi 48 (32-ch) and Navi 44 (16-ch) SKUs decode accurately");
	expect(rdna4multi::fallback_umc_channels(amdgpu::AsicId::Navi48, 0x7550u, 0xFFu) == 0u &&
	       rdna4multi::fallback_umc_channels(amdgpu::AsicId::Navi48, 0u, 0u) == 0u &&
	       !rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, 0u).valid,
	       "unknown/unavailable UMC channel count fails closed instead of fabricating 32-ch/64 MiB");

	// Reduced channel config (8-ch) dynamically scales display MALL budget
	const auto n44_8ch = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi44, 8u);
	expect(n44_8ch.valid && n44_8ch.displayMallBudgetMiB == 32u, "Navi 44 8-ch fits within 8-ch limit");
	const auto n44_4ch = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi44, 4u);
	expect(n44_4ch.valid && n44_4ch.displayMallBudgetMiB == 16u, "Navi 44 4-ch scales down to 16 MiB");
	expect(!rdna4multi::query_mall_profile(amdgpu::AsicId::Unknown, 16u).valid, "Unknown ASIC rejected");
}

void test_multihead_1_2_3_4_allocations() {
	const auto mall44 = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi44, 16u);
	const auto mall48 = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, 32u);

	rdna4multi::AllocatorConfig cfg {};
	cfg.maxDispClkKhz = 1600000u;
	cfg.maxDppClkKhz = 1150000u;
	cfg.allowOdmCombine = false;
	cfg.allowMst = false;
	cfg.compbufSegs = 4u;
	cfg.mall = mall44;

	// 1-head SST
	{
		rdna4multi::DisplayRequest reqs[4] {};
		reqs[0] = make_sst_req(10u, 1u, 2560u, 1440u, 241500u, true, 0u);
		const auto plan = rdna4multi::allocate_pipes(reqs, 1u, cfg);
		expect(plan.status == rdna4multi::AllocStatus::Ok, "1-head SST ok");
		expect(plan.activeDisplays == 1u && plan.totalPipesUsed == 1u, "1-head uses 1 pipe");
		expect(plan.heads[0].otg == 0u && plan.heads[0].dig == 1u, "1-head keeps pinned OTG0 / DIG1");
		expect(plan.heads[0].detSegsPrimary == 17u, "1-head receives 21 - 4 = 17 DET segs");
		expect(plan.heads[0].fitsMall && plan.allFitMall, "1440p fits 32 MiB MALL");
	}

	// 2-head SST (pinned primary OTG0 + secondary HDMI on DIG3)
	{
		rdna4multi::DisplayRequest reqs[4] {};
		reqs[0] = make_sst_req(10u, 1u, 3840u, 2160u, 594000u, true, 0u);
		reqs[1] = make_sst_req(20u, 3u, 2560u, 1440u, 241500u, false, 2u);
		reqs[1].isDp = false;
		const auto plan = rdna4multi::allocate_pipes(reqs, 2u, cfg);
		expect(plan.status == rdna4multi::AllocStatus::Ok, "2-head SST ok");
		expect(plan.totalPipesUsed == 2u, "2-head uses 2 pipes");
		expect(plan.heads[0].otg == 0u && plan.heads[1].otg == 2u, "2-head honors preferred OTG0 and OTG2");
		expect(plan.crbPlan.compbufSegs + plan.heads[0].detSegsPrimary + plan.heads[1].detSegsPrimary == 21u,
		       "2-head CRB budget sums to 21 segs");
		// 3840x2160x4 (~33.2 MiB) + 2560x1440x4 (~14.7 MiB) = ~47.9 MiB > 32 MiB (Navi 44) but < 64 MiB (Navi 48)
		expect(!plan.allFitMall, "2-head 4K+1440p exceeds 32 MiB Navi 44 MALL");

		auto cfg48 = cfg;
		cfg48.mall = mall48;
		const auto plan48 = rdna4multi::allocate_pipes(reqs, 2u, cfg48);
		expect(plan48.status == rdna4multi::AllocStatus::Ok && plan48.allFitMall,
		       "2-head 4K+1440p fits 64 MiB Navi 48 MALL");
	}

	// 3-head SST
	{
		rdna4multi::DisplayRequest reqs[4] {};
		reqs[0] = make_sst_req(1u, 0u, 2560u, 1440u, 241500u, true, 0u);
		reqs[1] = make_sst_req(2u, 1u, 2560u, 1440u, 241500u);
		reqs[2] = make_sst_req(3u, 2u, 1920u, 1080u, 148500u);
		const auto plan = rdna4multi::allocate_pipes(reqs, 3u, cfg);
		expect(plan.status == rdna4multi::AllocStatus::Ok, "3-head SST ok");
		expect(plan.activeDisplays == 3u && plan.totalPipesUsed == 3u, "3-head uses 3 pipes");
		expect(plan.usedPipeMask == 0x7u && plan.usedDigMask == 0x7u, "3-head unique pipes & DIGs");
		uint32_t sumDet = 0u;
		for (uint32_t i = 0u; i < 3u; ++i) {
			expect(plan.heads[i].detSegsPrimary >= rdna4multi::kMinDetSegsPerPipe, "3-head DET >= 3");
			sumDet += plan.heads[i].detSegsPrimary;
		}
		expect(plan.crbPlan.compbufSegs + sumDet == 21u, "3-head CRB budget == 21");
	}

	// 4-head SST across all 4 pipes (OTG0..3, DIG0..3)
	{
		rdna4multi::DisplayRequest reqs[4] {};
		reqs[0] = make_sst_req(1u, 0u, 3840u, 2160u, 594000u, true, 0u);
		reqs[1] = make_sst_req(2u, 1u, 2560u, 1440u, 241500u);
		reqs[2] = make_sst_req(3u, 2u, 1920u, 1080u, 148500u);
		reqs[3] = make_sst_req(4u, 3u, 1920u, 1080u, 148500u);
		const auto plan = rdna4multi::allocate_pipes(reqs, 4u, cfg);
		expect(plan.status == rdna4multi::AllocStatus::Ok, "4-head SST ok");
		expect(plan.activeDisplays == 4u && plan.totalPipesUsed == 4u, "4-head uses all 4 pipes");
		expect(plan.usedPipeMask == 0xFu && plan.usedOtgMask == 0xFu && plan.usedDigMask == 0xFu,
		       "4-head assigns distinct OTG0..3 and DIG0..3");
		uint32_t sumDet = 0u;
		for (uint32_t i = 0u; i < 4u; ++i) {
			expect(plan.heads[i].detSegsPrimary >= 4u, "4-head each pipe gets >= 4 DET segs (17/4)");
			sumDet += plan.heads[i].detSegsPrimary;
		}
		expect(plan.crbPlan.compbufSegs + sumDet == 21u, "4-head CRB budget == 21");
	}

	// SST DIG conflict fails closed
	{
		rdna4multi::DisplayRequest reqs[4] {};
		reqs[0] = make_sst_req(1u, 1u, 2560u, 1440u, 241500u, true, 0u);
		reqs[1] = make_sst_req(2u, 1u, 1920u, 1080u, 148500u);
		const auto plan = rdna4multi::allocate_pipes(reqs, 2u, cfg);
		expect(plan.status == rdna4multi::AllocStatus::DigConflict, "SST duplicate DIG rejected");
	}
}

void test_odm_combine_planning_dml_and_regs() {
	const auto mall48 = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, 32u);

	rdna4multi::AllocatorConfig cfg {};
	cfg.maxDispClkKhz = 1600000u;
	cfg.maxDppClkKhz = 1150000u;
	cfg.allowOdmCombine = false;
	cfg.compbufSegs = 4u;
	cfg.mall = mall48;

	// High pixel clock mode: 3840x2160@240 Hz (2199 MHz > 1150 MHz single-DPP ceiling) with 8 DSC slices.
	rdna4multi::DisplayRequest reqs[4] {};
	reqs[0] = make_sst_req(1u, 0u, 3840u, 2160u, 2199000u, true, 0u);
	reqs[0].dscEnabled = true;
	reqs[0].dscSlicesH = 8u;
	reqs[0].dscBppX16 = 192u; // 12.0 bpp
	reqs[1] = make_sst_req(2u, 2u, 2560u, 1440u, 241500u);

	// Default garnet-odm=0 must refuse 2:1 ODM combine fail-closed.
	const auto refused = rdna4multi::allocate_pipes(reqs, 2u, cfg);
	expect(refused.status == rdna4multi::AllocStatus::OdmRequiredButDisabled,
	       "2:1 ODM mode refused when garnet-odm != 1");

	// Enable garnet-odm=1: allocates OTG0 + partner pipe 1, plus pipe 2 for display 2 (3 pipes total).
	cfg.allowOdmCombine = true;
	const auto plan = rdna4multi::allocate_pipes(reqs, 2u, cfg);
	expect(plan.status == rdna4multi::AllocStatus::Ok, "2:1 ODM + secondary display succeeds");
	expect(plan.totalPipesUsed == 3u, "2:1 ODM + secondary uses 3 pipes");
	expect(plan.heads[0].odmCombine && plan.heads[0].otg == 0u && plan.heads[0].partnerPipe == 1u,
	       "primary 2:1 ODM combines pipe 0 + pipe 1");
	expect(plan.heads[0].segmentWidth == 1920u && plan.heads[0].dscSlicesPerOpp == 4u,
	       "4K240 8-slice splits to 1920 px and 4 slices per OPP");
	expect(plan.heads[1].otg == 2u && !plan.heads[1].odmCombine, "secondary gets pipe 2 in 1:1 bypass");
	expect(plan.heads[0].detSegsPrimary >= 5u && plan.heads[0].detSegsPartner >= 5u,
	       "DET budget splits evenly across both ODM pipes");

	// 2:1 ODM + 3 more displays requires 5 pipes > 4 -> InsufficientPipes
	reqs[2] = make_sst_req(3u, 1u, 1920u, 1080u, 148500u);
	reqs[3] = make_sst_req(4u, 3u, 1920u, 1080u, 148500u);
	const auto tooMany = rdna4multi::allocate_pipes(reqs, 4u, cfg);
	expect(tooMany.status == rdna4multi::AllocStatus::InsufficientPipes,
	       "2:1 ODM + 3 displays (5 pipes) fails closed");

	// Ultra-wide 7680x2160 (>5120 px) triggers 2:1 ODM even at low clock
	rdna4multi::DisplayRequest uw[4] {};
	uw[0] = make_sst_req(1u, 0u, 7680u, 2160u, 1080000u, true, 0u);
	expect(rdna4multi::needs_odm_combine(uw[0], 1200000u), "7680px width forces 2:1 ODM combine");
	const auto uwPlan = rdna4multi::allocate_pipes(uw, 1u, cfg);
	expect(uwPlan.status == rdna4multi::AllocStatus::Ok && uwPlan.heads[0].odmCombine &&
	       uwPlan.heads[0].segmentWidth == 3840u, "7680x2160 splits to 3840 px/segment");

	// Misaligned DSC slices (3 slices in 2:1 ODM) rejected fail-closed
	rdna4multi::DisplayRequest badDsc[4] {};
	badDsc[0] = make_sst_req(1u, 0u, 3840u, 2160u, 2199000u, true, 0u);
	badDsc[0].dscEnabled = true;
	badDsc[0].dscSlicesH = 3u;
	expect(rdna4multi::allocate_pipes(badDsc, 1u, cfg).status == rdna4multi::AllocStatus::DscSliceMisaligned,
	       "odd DSC slice count in 2:1 ODM rejected");

	// DML2.1 Result integration: apply_dml21_result supplies solved DET splits & ODM count
	rdna4dml::Result dml {};
	dml.compbufSegments = 5u;
	dml.streams[0].odmCount = 2u;
	dml.streams[0].dppCount = 2u;
	dml.streams[0].detSegments[0] = 6u;
	dml.streams[0].detSegments[1] = 6u;
	dml.streams[0].surfaceMallBytes = 33177600u;
	dml.streams[1].odmCount = 1u;
	dml.streams[1].dppCount = 1u;
	dml.streams[1].detSegments[0] = 4u;
	dml.streams[1].surfaceMallBytes = 14745600u;
	rdna4multi::DisplayRequest dmlReqs[4] {};
	dmlReqs[0] = make_sst_req(1u, 0u, 3840u, 2160u, 1188000u, true, 0u);
	dmlReqs[1] = make_sst_req(2u, 2u, 2560u, 1440u, 241500u);
	auto dmlCfg = cfg;
	expect(rdna4multi::apply_dml21_result(dml, dmlReqs, 2u, &dmlCfg), "apply_dml21_result succeeds");
	const auto dmlPlan = rdna4multi::allocate_pipes(dmlReqs, 2u, dmlCfg);
	expect(dmlPlan.status == rdna4multi::AllocStatus::Ok, "DML2.1-backed 2:1 ODM plan succeeds");
	expect(dmlPlan.crbPlan.compbufSegs == 5u && dmlPlan.heads[0].detSegsPrimary == 6u &&
	       dmlPlan.heads[0].detSegsPartner == 6u && dmlPlan.heads[1].detSegsPrimary == 4u,
	       "DML2.1 compbuf=5 + DET {6, 6, 4} = 21 preserved exactly");

	// 2:1 ODM DCN 4.01 register programming & allowlist/hazard verification
	const auto regs = rdna4multi::compute_odm_combine_regs(0u, 0u, 1u, 3840u, 2160u, true, true, 8u, 720u);
	expect(regs.valid && regs.enableCombine, "compute_odm_combine_regs valid for 4K 8-slice DSC");
	expect(regs.optcDataSourceSelect == (1u | (0u << 16) | (1u << 20) | (0xFu << 24) | (0xFu << 28)),
	       "OPTC_DATA_SOURCE_SELECT encodes 2 segments OPP0+OPP1");
	expect(regs.optcWidthControl == ((1920u) | (480u << 16)),
	       "OPTC_WIDTH_CONTROL encodes OPTC_SEGMENT_WIDTH=1920px and OPTC_DSC_SLICE_WIDTH=480px");
	expect(regs.optcMemoryConfig == 0x5u,
	       "OPTC_MEMORY_CONFIG allocates OPP0/OPP1 first preferred banks (2 bits/OPP: 0x01|0x04=0x05)");
	expect(rdna4modeset::odmMemoryConfigMask(2u, 3u, true, 3840u) == 0x50u &&
	       rdna4modeset::odmMemoryConfigMask(2u, 3u, true, 5120u) == 0xF0u &&
	       rdna4modeset::odmMemoryConfigMask(2u, 3u, false, 3840u) == 0u,
	       "odmMemoryConfigMask matches DCN 4.01 decide_odm_mem_bit_map (2 banks<=4096, 4 banks>4096, 0 bypass)");
	expect(regs.otgHTimingCntl == 1u, "OTG_H_TIMING_CNTL sets 2 px/clk div mode");
	expect(regs.dsclSplitSize == ((2160u << 16) | 1920u), "DSCL split width == 1920x2160");

	FakeOdmHw hw {};
	const uint32_t seg2 = dcn41_allow_expected_segs[2];
	const uint32_t seg3 = dcn41_allow_expected_segs[3];
	hw.regs[seg2 + rdna4multi::kSeg2Optc0DataSrcSel] = 0xFFF00000u;
	hw.regs[seg2 + rdna4multi::kSeg2Optc0WidthCtrl] = 3840u;
	hw.regs[seg2 + rdna4multi::kSeg2Optc0MemCfg] = 1u;
	hw.regs[seg2 + rdna4multi::kSeg2Otg0HTimingCntl] = 0u;
	hw.regs[seg2 + rdna4multi::kSeg2Otg0GlobalCtrl2] = 0u;
	hw.regs[seg2 + rdna4multi::kSeg2Hubp0Cntl + rdna4multi::kSeg2HubpStride] = 0x00000010u;
	hw.regs[seg2 + rdna4multi::kSeg2OppPipe0Control + rdna4multi::kSeg2OppStride] = 0u;

	expect(rdna4multi::program_odm_combine(hw.iface(), regs), "program_odm_combine succeeds");
	expect(!hw.sawHazard && !hw.sawDisallowed, "ODM writes stay inside allowlist and avoid 0x52ef");
	expect(hw.regs[seg2 + rdna4multi::kSeg2Optc0DataSrcSel] == regs.optcDataSourceSelect,
	       "OPTC_DATA_SOURCE_SELECT programmed");
	expect(hw.regs[seg2 + rdna4multi::kSeg2Otg0HTimingCntl] == 1u, "OTG_H_TIMING_CNTL programmed");
	expect(hw.regs[seg2 + rdna4multi::kSeg2Otg0MasterLock] == 0u, "OTG master update lock released");
	expect(hw.regs[seg3 + rdna4multi::kSeg3Mpcc0OppId + rdna4multi::kSeg3MpccStride] == 1u,
	       "MPCC1 bound to OPP1");
	expect(hw.regs[seg3 + rdna4multi::kSeg3MpcOut0Mux + rdna4multi::kSeg3MpcOutStride] == 0x4101u,
	       "MPC_OUT1_MUX selects MPCC1");

	// Rollback on write failure restores prior OPTC/OTG_H_TIMING_CNTL and releases lock
	FakeOdmHw failHw = hw;
	failHw.writeCount = 0u;
	failHw.failOnWriteNum = 12u; // fail mid-sequence
	const uint32_t priorSrc = failHw.regs[seg2 + rdna4multi::kSeg2Optc0DataSrcSel];
	const auto bypass = rdna4multi::compute_odm_combine_regs(0u, 0u, 1u, 3840u, 2160u, false);
	expect(!rdna4multi::program_odm_combine(failHw.iface(), bypass), "write error triggers failure");
	expect(failHw.regs[seg2 + rdna4multi::kSeg2Optc0DataSrcSel] == priorSrc, "OPTC_DATA_SOURCE_SELECT rolled back");
	expect(failHw.regs[seg2 + rdna4multi::kSeg2Otg0MasterLock] == 0u, "OTG lock released on rollback");

	// Clean 1:1 bypass restore detaches partner MPCC1
	expect(rdna4multi::program_odm_combine(hw.iface(), bypass), "1:1 bypass restore succeeds");
	expect(hw.regs[seg2 + rdna4multi::kSeg2Otg0HTimingCntl] == 0u, "OTG_H_TIMING_CNTL back to 1 px/clk");
	expect(hw.regs[seg3 + rdna4multi::kSeg3Mpcc0OppId + rdna4multi::kSeg3MpccStride] == rdna4multi::kMpccSrcNone,
	       "partner MPCC1 detached");

	// RMW preserves OTG_H_TIMING_DIV_MODE_MANUAL (bit 8) when switching back to 1:1 bypass
	hw.regs[seg2 + rdna4multi::kSeg2Otg0HTimingCntl] = rdna4multi::kOtgHDivModeManualBit | rdna4multi::kOtgHDivMode2Px;
	expect(rdna4multi::program_odm_combine(hw.iface(), bypass), "1:1 bypass RMW succeeds with manual bit set");
	expect(hw.regs[seg2 + rdna4multi::kSeg2Otg0HTimingCntl] == rdna4multi::kOtgHDivModeManualBit,
	       "program_odm_combine clears DIV_MODE[1:0] while preserving bit 8 (OTG_H_TIMING_DIV_MODE_MANUAL)");
}

void test_dp_mst_sideband_and_vcpi() {
	using namespace rdna4multi::mst;

	const auto cap = parse_mstm_cap(0x03u);
	expect(cap.mstCapable && cap.singleStreamSideband, "MSTM_CAP decodes MST + SSM");
	expect(!parse_mstm_cap(0x00u).mstCapable, "MSTM_CAP 0 reports no MST");
	expect(build_mstm_ctrl(true, true, true) == 0x07u, "MSTM_CTRL sets MST_EN | UP_REQ_EN | UPSTREAM_IS_SRC");

	// Build a valid LINK_ADDRESS ACK reply: 1 input port (port 0) + 2 connected SST outputs (ports 1, 2)
	std::vector<uint8_t> reply;
	reply.push_back(kSidebandLinkAddress); // ACK + reqId=0x01
	for (uint8_t i = 0u; i < 16u; ++i) reply.push_back(static_cast<uint8_t>(0x10u + i)); // branch GUID
	reply.push_back(3u); // 3 ports
	// Port 0: input port, peer=SourceOrBranch
	reply.push_back(static_cast<uint8_t>(0x80u | (1u << 4) | 0u));
	reply.push_back(0xC0u); // MCS=1, DDPS=1
	// Port 1: output port, peer=SstSink (3), connected
	reply.push_back(static_cast<uint8_t>((3u << 4) | 1u));
	reply.push_back(0x40u); // DDPS=1
	reply.push_back(0x14u); // DPCD 1.4
	for (uint8_t i = 0u; i < 16u; ++i) reply.push_back(static_cast<uint8_t>(0xA0u + i));
	reply.push_back(0x11u); // 1 SDP stream, 1 sink
	// Port 2: output port, peer=SstSink (3), connected
	reply.push_back(static_cast<uint8_t>((3u << 4) | 2u));
	reply.push_back(0x40u); // DDPS=1
	reply.push_back(0x14u);
	for (uint8_t i = 0u; i < 16u; ++i) reply.push_back(static_cast<uint8_t>(0xB0u + i));
	reply.push_back(0x00u);

	const auto parsed = parse_link_address_reply(reply.data(), reply.size());
	expect(parsed.status == MstStatus::Ok, "LINK_ADDRESS valid ACK parsed");
	expect(parsed.numPorts == 3u && parsed.connectedOutputCount == 2u, "3 ports, 2 connected outputs");
	expect(parsed.ports[0].inputPort && parsed.ports[0].portNumber == 0u, "port 0 is input");
	expect(!parsed.ports[1].inputPort && parsed.ports[1].peerType == PeerDeviceType::SstSink &&
	       parsed.ports[1].dpcdRev == 0x14u && parsed.ports[1].portNumber == 1u, "port 1 SST sink parsed");

	// Truncated reply fails closed
	expect(parse_link_address_reply(reply.data(), reply.size() - 5u).status == MstStatus::MalformedReply,
	       "truncated LINK_ADDRESS reply rejected");

	// NAK reply decoded cleanly
	uint8_t nak[19] {};
	nak[0] = static_cast<uint8_t>(0x80u | kSidebandLinkAddress);
	nak[17] = 0x04u; // BAD_PARAM
	nak[18] = 0x01u;
	const auto parsedNak = parse_link_address_reply(nak, sizeof(nak));
	expect(parsedNak.status == MstStatus::NakReply && parsedNak.nakReason == 0x04u, "LINK_ADDRESS NAK parsed");

	// Pure-integer PBN math checks
	const uint32_t pbn1080p60 = calc_pbn_uncompressed_rgb(148500u, 8u);
	const uint32_t pbn1440p60 = calc_pbn_uncompressed_rgb(241500u, 8u);
	const uint32_t pbn4k60_8b = calc_pbn_uncompressed_rgb(594000u, 8u);
	const uint32_t pbn4k60_dsc12 = calc_pbn_from_bpp_x16(594000u, 192u);
	expect(pbn1080p60 == 532u, "1080p60 8bpc RGB == 532 PBN");
	expect(pbn1440p60 == 864u, "1440p60 8bpc RGB == 864 PBN");
	expect(pbn4k60_8b == 2125u, "4K60 8bpc RGB == 2125 PBN");
	expect(pbn4k60_dsc12 == 1063u, "4K60 12bpp DSC == 1063 PBN");

	// 4-lane HBR2 (40 PBN/slot): 1080p60 = ceil(532/40) = 14 slots; 4x 1080p60 = 56 slots <= 63
	expect(calc_timeslots_for_pbn(pbn1080p60, 5400000u, 4u, false, false) == 14u, "1080p60 on HBR2 = 14 slots");
	// 4-lane HBR3 (60 PBN/slot): 1080p60 = ceil(532/60) = 9 slots
	expect(calc_timeslots_for_pbn(pbn1080p60, 8100000u, 4u, false, false) == 9u, "1080p60 on HBR3 = 9 slots");
	// 4-lane DP 2.1 UHBR10 (128b/132b): 4K60 8bpc = ~24 slots
	const uint32_t uhbrSlots = calc_timeslots_for_pbn(pbn4k60_8b, 10000000u, 4u, true, false);
	expect(uhbrSlots >= 23u && uhbrSlots <= 25u, "4K60 8bpc on DP 2.1 UHBR10 ~24 slots");

	// VCPI table gated OFF when mstEnabled == false
	VcpiTable tbl {};
	tbl.init(5400000u, 4u, false, false, false);
	expect(tbl.allocate(1u, pbn1080p60) == MstStatus::Disabled, "VCPI allocate refused when garnet-mst != 1");

	// 4-lane HBR2 MST: 3x 1440p60 (22 slots each -> 66 > 63): first 2 succeed (44 slots), 3rd rejected fail-closed!
	tbl.init(5400000u, 4u, false, false, true);
	VcpiEntry e1 {}, e2 {}, e3 {};
	expect(tbl.allocate(1u, pbn1440p60, &e1) == MstStatus::Ok, "MST stream 1 (1440p60) allocated");
	expect(e1.startSlot == 1u && e1.slotCount == 22u && e1.vcpi == 1u, "stream 1 gets slots 1..22");
	expect(tbl.allocate(2u, pbn1440p60, &e2) == MstStatus::Ok, "MST stream 2 (1440p60) allocated");
	expect(e2.startSlot == 23u && e2.slotCount == 22u && e2.vcpi == 2u, "stream 2 gets slots 23..44");
	expect(tbl.allocate(3u, pbn1440p60, &e3) == MstStatus::Oversubscribed,
	       "stream 3 (22 slots -> 66 > 63) rejected fail-closed");
	expect(tbl.usedSlots == 44u && tbl.active_count() == 2u, "oversubscription leaves table unmodified");

	// A 1080p60 stream (14 slots -> 44 + 14 = 58 <= 63) still fits on port 3!
	expect(tbl.allocate(3u, pbn1080p60, &e3) == MstStatus::Ok, "1080p60 (14 slots) fits in remaining 19 slots");
	expect(e3.startSlot == 45u && e3.slotCount == 14u && tbl.usedSlots == 58u, "stream 3 gets slots 45..58");

	// Releasing stream 1 compacts stream 2 (23->1) and stream 3 (45->23) downward
	expect(tbl.release(e1.vcpi) == MstStatus::Ok, "release stream 1 ok");
	expect(tbl.usedSlots == 36u && tbl.active_count() == 2u, "usedSlots updated to 36");
	bool found2 = false, found3 = false;
	for (uint32_t i = 0u; i < kMaxVcpiStreams; ++i) {
		if (!tbl.entries[i].active) continue;
		if (tbl.entries[i].vcpi == e2.vcpi) { found2 = (tbl.entries[i].startSlot == 1u); }
		if (tbl.entries[i].vcpi == e3.vcpi) { found3 = (tbl.entries[i].startSlot == 23u); }
	}
	expect(found2 && found3, "release compacts subsequent VCPI start slots contiguously");

	// DPCD payload allocate encoding & validation
	uint8_t dpcdAlloc[3] {};
	expect(build_payload_allocate_dpcd(e3.vcpi, 23u, 14u, dpcdAlloc) &&
	       dpcdAlloc[0] == e3.vcpi && dpcdAlloc[1] == 23u && dpcdAlloc[2] == 14u,
	       "DPCD 0x1C0..0x1C2 payload allocate encoding");
	expect(!build_payload_allocate_dpcd(1u, 55u, 10u, dpcdAlloc), "DPCD slot overflow (>63) rejected");
	build_clear_payload_table_dpcd(dpcdAlloc);
	expect(dpcdAlloc[0] == 0u && dpcdAlloc[1] == 0u && dpcdAlloc[2] == 0x3Fu, "DPCD clear table == {0,0,0x3F}");

	// 4-head allocation combining 3 DP MST streams sharing parent DIG0 + 1 SST HDMI on DIG3
	rdna4multi::AllocatorConfig mCfg {};
	mCfg.maxDispClkKhz = 1600000u;
	mCfg.maxDppClkKhz = 1150000u;
	mCfg.allowMst = true;
	mCfg.compbufSegs = 4u;
	mCfg.mall = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, 32u);

	rdna4multi::DisplayRequest mix[4] {};
	for (uint32_t i = 0u; i < 3u; ++i) {
		mix[i] = make_sst_req(100u + i, 0u, 1920u, 1080u, 148500u, i == 0u, i == 0u ? 0u : rdna4multi::kPipeNone);
		mix[i].isMst = true;
		mix[i].mstVcpi = static_cast<uint8_t>(i + 1u);
	}
	mix[3] = make_sst_req(200u, 3u, 2560u, 1440u, 241500u);
	mix[3].isDp = false;

	const auto mixPlan = rdna4multi::allocate_pipes(mix, 4u, mCfg);
	expect(mixPlan.status == rdna4multi::AllocStatus::Ok, "3 MST (shared DIG0) + 1 SST HDMI (DIG3) succeeds");
	expect(mixPlan.totalPipesUsed == 4u && mixPlan.usedOtgMask == 0xFu, "all 4 OTGs assigned");
	expect(mixPlan.heads[0].dig == 0u && mixPlan.heads[1].dig == 0u && mixPlan.heads[2].dig == 0u &&
	       mixPlan.heads[3].dig == 3u, "MST streams share parent DIG0 while SST keeps DIG3");

	// Same mix with allowMst = false fails closed
	mCfg.allowMst = false;
	expect(rdna4multi::allocate_pipes(mix, 4u, mCfg).status == rdna4multi::AllocStatus::MstRequiredButDisabled,
	       "MST allocation refused when garnet-mst != 1");
}

void test_live_clock_ceiling_resolution_4k120() {
	const uint32_t dpmLevels[3] = { 600000u, 1400000u, 2000000u };
	expect(rdna4multi::resolve_max_clock_khz(0u, dpmLevels, 3u, rdna4multi::kSingleDppDefaultMaxClkKhz) == 2000000u,
	       "live DPM snapshot ceiling overrides conservative 1150 MHz default");
	expect(rdna4multi::resolve_max_clock_khz(1800000u, dpmLevels, 3u, rdna4multi::kSingleDppDefaultMaxClkKhz) == 1800000u,
	       "explicit non-zero caller clock ceiling wins over snapshot");
	expect(rdna4multi::resolve_max_clock_khz(0u, nullptr, 0u, rdna4multi::kSingleDppDefaultMaxClkKhz) ==
	           rdna4multi::kSingleDppDefaultMaxClkKhz,
	       "absent snapshot falls back to conservative 1150 MHz default");

	// 4K@120Hz primary (1188 MHz) + 1440p@60Hz secondary (248.88 MHz) with live 2000 MHz
	// DISPCLK/DPPCLK must succeed in 1:1 bypass without requiring ODM combine.
	rdna4multi::AllocatorConfig liveCfg {};
	liveCfg.maxDispClkKhz = rdna4multi::resolve_max_clock_khz(0u, dpmLevels, 3u, 0u);
	liveCfg.maxDppClkKhz  = rdna4multi::resolve_max_clock_khz(0u, dpmLevels, 3u, rdna4multi::kSingleDppDefaultMaxClkKhz);
	liveCfg.allowOdmCombine = false;
	liveCfg.compbufSegs = 1u;
	liveCfg.mall = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, 32u);

	rdna4multi::DisplayRequest reqs[4] {};
	reqs[0] = make_sst_req(1u, 0u, 3840u, 2160u, 1188000u, true, 0u);
	reqs[1] = make_sst_req(2u, 1u, 2560u, 1440u, 248880u, false, 1u);
	const auto livePlan = rdna4multi::allocate_pipes(reqs, 2u, liveCfg);
	expect(livePlan.status == rdna4multi::AllocStatus::Ok && livePlan.totalPipesUsed == 2u &&
	       !livePlan.heads[0].odmCombine && !livePlan.heads[1].odmCombine,
	       "4K@120Hz + 1440p@60Hz succeeds without ODM when live 2000 MHz DPPCLK snapshot is populated");

	// 4K@240Hz (2199 MHz > 2000 MHz) still requires ODM combine fail-closed when allowOdmCombine=false.
	reqs[0].pixelClockKhz = 2199000u;
	expect(rdna4multi::allocate_pipes(reqs, 2u, liveCfg).status == rdna4multi::AllocStatus::OdmRequiredButDisabled,
	       "4K@240Hz still requires ODM combine even with 2000 MHz live DPPCLK");

	// Live 2:1 ODM primary (preferredOtg=0, preferredPartnerPipe=2, non-adjacent partner) alongside a
	// secondary display must preserve BOTH primary pipes (0 + 2) and assign secondary to a disjoint pipe (1).
	liveCfg.allowOdmCombine = true;
	reqs[0].forceOdm2to1 = true;
	reqs[0].preferredOtg = 0u;
	reqs[0].preferredPartnerPipe = 2u;
	reqs[0].hasDmlDet = true;
	reqs[0].dmlDetSegs[0] = 6u;
	reqs[0].dmlDetSegs[1] = 6u;
	reqs[1].preferredOtg = 2u; // collides with primary's live partner pipe -> must be relocated!
	reqs[1].hasDmlDet = true;
	reqs[1].dmlDetSegs[0] = 3u;
	const auto odmDualPlan = rdna4multi::allocate_pipes(reqs, 2u, liveCfg);
	expect(odmDualPlan.status == rdna4multi::AllocStatus::Ok &&
	       odmDualPlan.heads[0].odmCombine &&
	       odmDualPlan.heads[0].otg == 0u && odmDualPlan.heads[0].partnerPipe == 2u &&
	       odmDualPlan.heads[1].otg != 0u && odmDualPlan.heads[1].otg != 2u &&
	       odmDualPlan.crbPlan.detSegs[0] == 6u && odmDualPlan.crbPlan.detSegs[2] == 6u &&
	       odmDualPlan.crbPlan.detSegs[odmDualPlan.heads[1].hubp] == 3u,
	       "secondary avoids primary live 2:1 ODM partner pipe and accounts for both primary DETs");
}

} // namespace

int main() {
	test_boot_latches_and_mall_profiles();
	test_multihead_1_2_3_4_allocations();
	test_odm_combine_planning_dml_and_regs();
	test_dp_mst_sideband_and_vcpi();
	test_live_clock_ceiling_resolution_4k120();
	std::printf("dcn_odm_mst_test: %d checks, %d failed\n", gChecks, gFailed);
	return gFailed ? 1 : 0;
}
