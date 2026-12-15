// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_multihead_dml.cpp: Kernel runtime wrapper for joint 1..4-stream DML 2.1
// planning using dynamic ASIC, validated AtomBIOS board table, and live DAL clocks.
#include "dcn41_multihead_dml.h"
#include "dcn_internal.hpp"
#include "dcn41_dml21_soc.h"
#include "dcn_multihead.h"
#include "amd/amdgpu_asic.h"

namespace rdna4dcn {
namespace {

struct MultiHeadDmlScratch {
	rdna4atom::Board        board;
	rdna4dal::ClockSnapshot clocks;
	rdna4dml::Soc           soc;
	rdna4dml::Input         input;
	rdna4dml::Result        result;
};

rdna4multi::MallProfile mall_profile_from_live(GarnetDriver *owner,
                                               const amdgpu::AsicInfo *asic,
                                               const rdna4dal::ClockSnapshot &snap) {
	if (!asic) return rdna4multi::MallProfile {};
	uint32_t channels = 0u;
	if (snap.umcChannels >= 2u) {
		channels = snap.umcChannels;
	} else if (owner && owner->deviceContext()) {
		const auto *dev = owner->deviceContext();
		channels = rdna4multi::fallback_umc_channels(asic->id, dev->pciDeviceId, dev->pciRevId);
	}
	if (channels < 2u) return rdna4multi::MallProfile {};
	return rdna4multi::query_mall_profile(asic->id, channels);
}

} // namespace

rdna4mhdml::JointPlan *allocJointMultiHeadPlan() {
	auto *plan = static_cast<rdna4mhdml::JointPlan *>(IOMalloc(sizeof(rdna4mhdml::JointPlan)));
	if (plan) {
		bzero(plan, sizeof(*plan));
	}
	return plan;
}

void freeJointMultiHeadPlan(rdna4mhdml::JointPlan *plan) {
	if (plan) {
		IOFree(plan, sizeof(rdna4mhdml::JointPlan));
	}
}

__attribute__((noinline))
bool solveMultiHeadDml(GarnetDriver *owner,
                       const rdna4mhdml::HeadStreamSpec *specs,
                       uint32_t count,
                       rdna4mhdml::JointPlan *outPlan) {
	if (!outPlan) {
		return false;
	}
	rdna4mhdml::reset_joint_plan(outPlan);
	if (!owner || !specs || count == 0u || count > rdna4dml::kMaxStreams) {
		outPlan->failStage = rdna4mhdml::FailStage::BadArgs;
		outPlan->failDetail = count;
		return false;
	}

	const amdgpu::AsicInfo *asic = amdgpu::asic_current();
	if (!asic || asic->id == amdgpu::AsicId::Unknown) {
		outPlan->failStage = rdna4mhdml::FailStage::NoAsic;
		return false;
	}

	auto *scratch = static_cast<MultiHeadDmlScratch *>(IOMalloc(sizeof(MultiHeadDmlScratch)));
	if (!scratch) {
		outPlan->failStage = rdna4mhdml::FailStage::Oom;
		return false;
	}
	bzero(scratch, sizeof(*scratch));

	bool ok = false;
	if (!owner->validatedAtomBoard(&scratch->board)) {
		outPlan->failStage = rdna4mhdml::FailStage::NoBoard;
	} else if (!dcn_dal_refresh_clock_snapshot(owner, &scratch->clocks)) {
		outPlan->failStage = rdna4mhdml::FailStage::NoClocks;
	} else if (!rdna4dml::prepareSoc(asic->id, scratch->board, scratch->clocks,
	                                 rdna4dml::PowerSource::AC, scratch->soc)) {
		outPlan->failStage = rdna4mhdml::FailStage::PrepareSoc;
		outPlan->failDetail = scratch->clocks.umcChannels ? scratch->clocks.umcChannels : scratch->board.channels;
	} else {
		const uint32_t dispCount = (scratch->clocks.dispclk.count <= rdna4dal::kDpmMaxLevels)
		                               ? scratch->clocks.dispclk.count
		                               : 0u;
		const uint32_t dppCount  = (scratch->clocks.dppclk.count <= rdna4dal::kDpmMaxLevels)
		                               ? scratch->clocks.dppclk.count
		                               : 0u;
		rdna4multi::AllocatorConfig cfg {};
		cfg.maxDispClkKhz = rdna4multi::resolve_max_clock_khz(
		    0u, scratch->clocks.dispclk.kHz, dispCount, 0u);
		cfg.maxDppClkKhz = rdna4multi::resolve_max_clock_khz(
		    0u, scratch->clocks.dppclk.kHz, dppCount, rdna4multi::kSingleDppDefaultMaxClkKhz);
		cfg.allowOdmCombine = odmCombineAllowed(/*modeRequired=*/true);
		cfg.allowMst = dpMstLatchedOn();
		cfg.mall = mall_profile_from_live(owner, asic, scratch->clocks);

		ok = rdna4mhdml::plan_joint_multihead(
		    scratch->soc, specs, count, cfg, outPlan, &scratch->input, &scratch->result);
	}

	IOFree(scratch, sizeof(MultiHeadDmlScratch));
	return ok;
}

} // namespace rdna4dcn
