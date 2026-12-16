// Kernel runtime glue for DCN 4.01 DML2.1 solve, CRB/DET/WM/TTU, FAMS2 v2.1,
// SubVP phantom-pipe MALL, and cursor MALL.
#include "dcn41_fams2_runtime.h"

#include "GarnetDriver.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_init.h"
#include "amd/amdgpu_smu.h"
#include "amd/native_disp.h"
#include "amd/rdna4_log.h"
#include "amd/smu_dal.h"
#include "dcn.hpp"

#include <IOKit/IOLib.h>
#include <machine/machine_routines.h>
#include <string.h>

namespace rdna4fams2rt {
namespace {

constexpr uint32_t kFams2SubmitTimeoutUs = 500000u;

struct KernelOpsCookie {
	GarnetDriver *driver { nullptr };
	bool          allowUclkPin { false };
};

bool ops_dal_active(void *) { return rdna4dcn::dcn_dal_dmub_active(); }
bool ops_dal_faulted(void *) { return rdna4dcn::dcn_dal_dmub_faulted(); }
uint8_t ops_dal_fams2_ver(void *) { return rdna4dcn::dcn_dal_dmub_fams2_ver(); }

void ops_note_fams2_armed(void *, bool armed) {
	rdna4dcn::dcn_dal_dmub_note_fams2_armed(armed);
}

void ops_publish_flip_route(void *, bool active, uint32_t mainPipe, uint32_t phantomPipe) {
	rdna4dcn::dcn_fams2_set_flip_route(active, mainPipe, phantomPipe);
}

bool ops_submit_dmub_batch(void *, const dcn41_dmub_cmd *cmds, uint32_t count) {
	if (!cmds || count == 0u || !rdna4dcn::dcn_dal_dmub_active()) return false;
	return rdna4dcn::dcn_dal_dmub_submit_batch(cmds, count, kFams2SubmitTimeoutUs) == DCN41_OK;
}

bool ops_pin_uclk_top(void *cookie) {
	const auto *c = static_cast<const KernelOpsCookie *>(cookie);
	if (!c || !c->allowUclkPin || !c->driver) return false;
	amdgpu::SmuSeq smu;
	if (!smu.held) return false;
	auto *dev = c->driver->deviceContext();
	const auto *bringup = c->driver->bringupContext();
	if (!dev || !dev->smuOnline || !bringup || bringup->dev != dev ||
	    !bringup->gfxOffSleepObserved || bringup->smu.sleepPending ||
	    bringup->smu.wakeUnverified || dev->graphicsPowerQuarantined()) {
		return false;
	}
	return amdgpu::smu_pin_uclk_top(*dev) == kIOReturnSuccess;
}

uint32_t software_occupied_pipe_mask() {
	return 0u;
}

bool fill_primary_mode(const KernelArmParams &p, PrimaryModeInput &out) {
	out = {};
	if (!p.output.found || p.timing.width == 0u || p.timing.height == 0u ||
	    p.timing.hBlank == 0u || p.timing.vBlank == 0u || p.timing.pixelClockHz < 1000ull) {
		return false;
	}
	out.hActive = p.timing.width;
	out.hTotal = static_cast<uint32_t>(p.timing.hTotal());
	out.hFront = p.timing.hSyncOffset;
	out.hSync = p.timing.hSyncWidth;
	out.vActive = p.timing.height;
	out.vTotal = static_cast<uint32_t>(p.timing.vTotal());
	out.vFront = p.timing.vSyncOffset;
	out.vSync = p.timing.vSyncWidth;
	out.pixelKHz = static_cast<uint32_t>((p.timing.pixelClockHz + 500ull) / 1000ull);
	out.pitchPixels = p.pitchPixels ? p.pitchPixels : p.timing.width;
	out.hPositive = p.timing.hPositive;
	out.vPositive = p.timing.vPositive;
	out.isDp = p.output.isDp;
	out.bpc = p.bpc ? p.bpc : 8u;
	out.cursorEnabled = p.cursor.visible && p.cursor.width > 0u && p.cursor.height > 0u;
	out.cursorWidth = p.cursor.width;
	out.cursorHeight = p.cursor.height;

	if (!p.output.isDp) {
		out.lanes = 0u;
		const bool hdmiDscOk = p.dscEnabled && p.dscSlices > 0u && p.dscBppX16 > 0u;
		out.dscEnabled = hdmiDscOk;
		out.dscSlices = hdmiDscOk ? p.dscSlices : 0u;
		out.dscBppX16 = hdmiDscOk ? p.dscBppX16 : 0u;
		out.outputYCbCr420 = !hdmiDscOk && p.outputYCbCr420;
		return true;
	}

	out.dpLinkRateCode = p.activeLinkRate ? p.activeLinkRate : p.dpcd.curLinkBwSet;
	out.lanes = p.dpcd.curLaneCountSet ? p.dpcd.curLaneCountSet : 4u;
	out.dscEnabled = p.dscEnabled;
	if (p.dscEnabled) {
		out.dscSlices = p.dscSlices
		                    ? p.dscSlices
		                    : static_cast<uint8_t>(rdna4modeset::chooseDscSlicesH(p.timing.width, p.dpcd));
		out.dscBppX16 = p.dscBppX16 ? p.dscBppX16 : static_cast<uint16_t>(12u * 16u);
	}
	return true;
}

struct DisplayLeaseGuard {
	GarnetDriver *driver { nullptr };
	uint64_t      token { 0u };
	bool          ok { false };
	DisplayLeaseGuard(GarnetDriver *d, uint64_t ownerId, uint32_t kind, bool allowRide,
	                  bool allowStopFallback = false) : driver(d) {
		if (!driver) return;
		if (allowRide && ((ownerId != 0u && driver->displayGateHeldFor(ownerId)) ||
		                  driver->displayGateHeldFor(0u))) {
			ok = true;
			return;
		}
		if (kind == rdna4peer::kLeaseDisplayStop) {
			ok = driver->displayGateBegin(rdna4peer::kLeaseDisplayStop, 0u, &token);
			return;
		}
		if (ownerId != 0u) {
			ok = driver->displayGateBegin(kind, ownerId, &token);
		}
		if (!ok && allowStopFallback) {
			ok = driver->displayGateBegin(rdna4peer::kLeaseDisplayStop, 0u, &token);
		}
	}
	~DisplayLeaseGuard() {
		if (driver && token != 0u) driver->displayGateEnd(token);
	}
};

} // namespace

ArmResult kernel_configure_mode(RuntimeState &state, const KernelArmParams &params) {
	ArmResult res {};
	if (state.underflowLatched) {
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}
	// Phase 1 runs heap allocation and soft-float DML2.1 solve strictly outside IRQ and display leases.
	if (!params.driver || !params.output.found || params.output.otg >= rdna4det::kNumPipes ||
	    !params.hw.rdSeg2 || !params.hw.wrSeg2 || ml_at_interrupt_context() ||
	    rdna4displaytxn::held_for(0u)) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	// Only invoke DML2.1 / A3 / FAMS2 / SubVP when DAL DMUB is active; otherwise fall
	// back to legacy 9-seg DET0 untouched.
	const bool dalActive = rdna4dcn::dcn_dal_dmub_active();
	const bool dalFaulted = rdna4dcn::dcn_dal_dmub_faulted();
	if (dalFaulted) {
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}
	if (!dalActive) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	const bool disp2Active = rdna4dcn::autoSecondaryIsActive();
	if (disp2Active || !params.det0Allowed) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}

	const auto *asic = amdgpu::asic_current();
	if (!asic || asic->id == amdgpu::AsicId::Unknown) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}

	// Heap-allocate request + plan to stay far below the 16 KiB XNU kernel stack ceiling.
	struct HeapScratch {
		SolveRequest req;
		SolvePlan    plan;
	};
	auto *scratch = static_cast<HeapScratch *>(IOMalloc(sizeof(HeapScratch)));
	if (!scratch) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	bzero(scratch, sizeof(*scratch));

	// Phase 1: Gather validated VFCT board + 7-domain PMFW clock snapshot + run soft-float
	// DML2.1 solve strictly outside rdna4_display_txn and SmuSeq.
	scratch->req.asic = asic->id;
	scratch->req.boardValid = params.driver->validatedAtomBoard(&scratch->req.board);
	scratch->req.clocksValid = rdna4dcn::dcn_dal_clock_snapshot(&scratch->req.clocks);
	if (!scratch->req.clocksValid && dalActive) {
		scratch->req.clocksValid = rdna4dcn::dcn_dal_refresh_clock_snapshot(params.driver, &scratch->req.clocks);
	}
	const bool vrrActive = rdna4dcn::vrrAnyPipeActive();
	scratch->req.powerSource = rdna4dml::PowerSource::AC;
	scratch->req.fams2Allowed = params.fams2Allowed && !vrrActive;
	scratch->req.mallAllowed = params.mallAllowed && !vrrActive;
	scratch->req.dalActive = dalActive;
	scratch->req.dalFaulted = dalFaulted;
	scratch->req.dalFams2Ver = rdna4dcn::dcn_dal_dmub_fams2_ver();

	Phase1Fail p1Fail = Phase1Fail::kNone;
	if (!scratch->req.boardValid) {
		p1Fail = Phase1Fail::kNoBoard;
	} else if (!scratch->req.clocksValid) {
		p1Fail = Phase1Fail::kNoClocks;
	} else if (!fill_primary_mode(params, scratch->req.mode)) {
		p1Fail = Phase1Fail::kBadMode;
	} else if (!prepare_and_solve(scratch->req, &rdna4dml::solve, scratch->plan, &p1Fail)) {
		if (p1Fail == Phase1Fail::kNone) p1Fail = Phase1Fail::kSolveFailed;
	}
	if (p1Fail != Phase1Fail::kNone) {
		const uint8_t logRate = scratch->req.mode.dpLinkRateCode
		                            ? scratch->req.mode.dpLinkRateCode
		                            : (params.activeLinkRate ? params.activeLinkRate : params.dpcd.curLinkBwSet);
		const uint8_t logLanes = scratch->req.mode.lanes ? scratch->req.mode.lanes : params.dpcd.curLaneCountSet;
		const uint32_t logPitch = scratch->req.mode.pitchPixels ? scratch->req.mode.pitchPixels : params.pitchPixels;
		RDNA4LOG("fams2-rt: phase1 fallback (fail=%u board=%u clocks=%u dsc=%u %ux%u@%ukHz rate=0x%02x lanes=%u pitch=%u fams2Ver=0x%02x)",
		         static_cast<unsigned>(p1Fail),
		         scratch->req.boardValid ? 1u : 0u,
		         scratch->req.clocksValid ? 1u : 0u,
		         params.dscEnabled ? 1u : 0u,
		         params.timing.width, params.timing.height,
		         static_cast<unsigned>((params.timing.pixelClockHz + 500ull) / 1000ull),
		         static_cast<unsigned>(logRate),
		         static_cast<unsigned>(logLanes),
		         logPitch,
		         static_cast<unsigned>(scratch->req.dalFams2Ver));
		IOFree(scratch, sizeof(HeapScratch));
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}

	// Phase 2: Acquire a fresh local display lease, re-check sleep/shutdown and Metal scanout
	// admission under that lease, and program A3 + SubVP + FAMS2 v2.1 atomically.
	// Release DisplayLeaseGuard BEFORE Phase 3 DALSMC so SmuSeq never nests inside a display lease.
	bool needSubvp = false;
	{
		DisplayLeaseGuard lease(params.driver, params.ownerId, rdna4peer::kLeaseLocalDisplay,
		                        /*allowRide=*/false);
		const bool transitionsBlocked = garnet_primary_fb_transitions_blocked();
		if (!lease.ok || transitionsBlocked) {
			RDNA4LOG("fams2-rt: phase2 blocked (lease=%u transitionsBlocked=%u)",
			         lease.ok ? 1u : 0u, transitionsBlocked ? 1u : 0u);
			IOFree(scratch, sizeof(HeapScratch));
			res.outcome = ArmOutcome::kFailedClosed;
			return res;
		}

		KernelOpsCookie cookie { params.driver, false };
		RuntimeOps ops {};
		ops.hw = params.hw;
		ops.cookie = &cookie;
		ops.dalActive = ops_dal_active;
		ops.dalFaulted = ops_dal_faulted;
		ops.dalFams2Ver = ops_dal_fams2_ver;
		ops.submitDmubBatch = ops_submit_dmub_batch;
		ops.pinUclkTop = ops_pin_uclk_top;
		ops.noteFams2Armed = ops_note_fams2_armed;
		ops.publishFlipRoute = ops_publish_flip_route;

		ArmContext ctx {};
		ctx.ownerId = params.ownerId;
		ctx.modeGeneration = params.modeGeneration;
		ctx.mainPipe = params.output.otg;
		ctx.softwareOccupiedPipeMask = software_occupied_pipe_mask();
		const bool vrrLive = rdna4dcn::vrrAnyPipeActive();
		ctx.det0Allowed = params.det0Allowed;
		ctx.disp2Active = disp2Active;
		ctx.fams2Allowed = params.fams2Allowed && !vrrLive;
		ctx.mallAllowed = params.mallAllowed && !vrrLive;
		ctx.subvpStage = params.subvpStage;
		ctx.mode = scratch->req.mode;

		res = arm_hardware(state, ops, ctx, scratch->plan);
		needSubvp = state.requiresSubvp;
	}

	// Phase 3: Run SMU DALSMC FAMS2/SubVP/CAB handshake outside DisplayLeaseGuard.
	if (res.dalsmcPending) {
		auto *dev = params.driver->deviceContext();
		const auto *bringup = params.driver->bringupContext();
		const bool smuReady = dev && dev->smuOnline && bringup && bringup->dev == dev &&
		                      !bringup->smu.sleepPending && !bringup->smu.wakeUnverified &&
		                      !dev->graphicsPowerQuarantined();
		const kern_return_t dalRc = smuReady
		                                ? amdgpu::smu_dal_arm_fams2_subvp(*dev, res.cabWays)
		                                : kIOReturnNotReady;
		if (dalRc == kIOReturnSuccess) {
			commit_dalsmc_arm(state, res, params.subvpStage, needSubvp);
		} else {
			RDNA4LOG("fams2-rt: phase3 DALSMC arm failed (rc=0x%x cabWays=%u stage=%u); disarming",
			         static_cast<unsigned>(dalRc), static_cast<unsigned>(res.cabWays),
			         static_cast<unsigned>(params.subvpStage));
			(void)kernel_disarm(state, params.driver, params.ownerId, params.hw,
			                    DisarmReason::Modeset, /*pinUclk=*/false);
			res.outcome = ArmOutcome::kFailedClosed;
			res.phantomPipe = kNoPipe;
			res.fams2CmdCount = 0u;
			res.cabWays = 0u;
			res.dalsmcPending = false;
		}
	}

	RDNA4LOG("fams2-rt: mode=%ux%u@%ukHz dsc=%u stage=%u outcome=%u det=%u compbuf=%u phantom=%d cmds=%u cabWays=%u pstate=%u unpinOk=%u",
	         scratch->req.mode.hActive, scratch->req.mode.vActive, scratch->req.mode.pixelKHz,
	         scratch->req.mode.dscEnabled ? 1u : 0u, static_cast<unsigned>(params.subvpStage),
	         static_cast<unsigned>(res.outcome), res.mainDetSegs, res.compbufSegs,
	         res.phantomPipe == kNoPipe ? -1 : static_cast<int>(res.phantomPipe),
	         res.fams2CmdCount, static_cast<unsigned>(res.cabWays),
	         scratch->plan.solved.uclkPstateSupported ? 1u : 0u,
	         state.uclkUnpinAllowed ? 1u : 0u);

	IOFree(scratch, sizeof(HeapScratch));
	return res;
}

DisarmResult kernel_disarm(RuntimeState &state, GarnetDriver *driver, uint64_t ownerId,
                           const rdna4det::Hw &hw, DisarmReason reason, bool pinUclk) {
	DisarmResult out {};
	if (!state.fams2Armed && !state.subvpArmed && !state.mallTouched && !state.dalsmcArmed) {
		if (reason == DisarmReason::Underflow) state.underflowLatched = true;
		return out;
	}

	// Step 1: Pin UCLK before acquiring any display lease so SmuSeq never nests inside rdna4_display_txn.
	if (pinUclk) {
		KernelOpsCookie pinCookie { driver, true };
		out.uclkPinAttempted = true;
		out.uclkPinned = ops_pin_uclk_top(&pinCookie);
	}

	const bool hadDalsmc = state.dalsmcArmed;
	const bool hadCab = state.dalsmcCabWays > 0u;
	bool leaseOk = false;

	// Step 2 & 3: Hold (or ride) a display lease across CW4 FAMS2 disable and phantom/MALL clears.
	{
		const bool isStop = (reason == DisarmReason::DriverStop);
		DisplayLeaseGuard lease(driver, ownerId, rdna4peer::kLeaseLocalDisplay,
		                        /*allowRide=*/true, /*allowStopFallback=*/isStop);
		leaseOk = lease.ok;

		KernelOpsCookie cookie { driver, false };
		RuntimeOps ops {};
		ops.hw = lease.ok ? hw : rdna4det::Hw {};
		ops.cookie = &cookie;
		ops.dalActive = ops_dal_active;
		ops.dalFaulted = ops_dal_faulted;
		ops.dalFams2Ver = ops_dal_fams2_ver;
		ops.submitDmubBatch = lease.ok ? ops_submit_dmub_batch : nullptr;
		ops.pinUclkTop = nullptr;
		ops.noteFams2Armed = ops_note_fams2_armed;
		ops.publishFlipRoute = ops_publish_flip_route;

		const DisarmResult inner = disarm(state, ops, reason, /*smuAwake=*/false);
		out.dmubDisabled = inner.dmubDisabled;
		out.pipesCleared = inner.pipesCleared;
	}

	// Step 4: Reverse DALSMC FAMS2/CAB handshake outside DisplayLeaseGuard.
	if (hadDalsmc && driver) {
		auto *dev = driver->deviceContext();
		const auto *bringup = driver->bringupContext();
		if (dev && dev->smuOnline && bringup && bringup->dev == dev &&
		    !bringup->smu.sleepPending && !bringup->smu.wakeUnverified &&
		    !dev->graphicsPowerQuarantined()) {
			out.dalsmcDisarmed = amdgpu::smu_dal_disarm_fams2_subvp(*dev, hadCab) == kIOReturnSuccess;
		}
	}

	RDNA4LOG("fams2-rt: disarmed (reason=%u lease=%u pin=%u/%u dmub=%u pipes=%u dalsmc=%u underflowLatched=%u)",
	         static_cast<unsigned>(reason), leaseOk ? 1u : 0u,
	         out.uclkPinAttempted ? 1u : 0u, out.uclkPinned ? 1u : 0u,
	         out.dmubDisabled ? 1u : 0u, out.pipesCleared ? 1u : 0u,
	         out.dalsmcDisarmed ? 1u : 0u, state.underflowLatched ? 1u : 0u);
	return out;
}

rdna4pwr::Fams2ModeProof kernel_build_proof(const RuntimeState &state, bool fams2Allowed,
                                            uint64_t liveModeGeneration, bool externalUnderflowLatched) {
	return state.build_proof(fams2Allowed, rdna4dcn::dcn_dal_dmub_active(),
	                         rdna4dcn::dcn_dal_dmub_faulted(), rdna4dcn::dcn_dal_dmub_fams2_ver(),
	                         liveModeGeneration, externalUnderflowLatched);
}

} // namespace rdna4fams2rt
