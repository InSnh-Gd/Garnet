// dcn41_hdmi_auto.cpp: Automatic experimental DP + HDMI simultaneous dual-display bringup,
// HPD hotplug/re-probe, and S3 suspend/resume lifecycle (behind garnet-dual-display=1, default OFF).
#include "dcn_internal.hpp"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn_hdmi_modeset.h"
#include "dcn_multihead.h"
#include "GarnetDisplayNub.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "amd/native_fb_pure.h"
#include "dp_edid_aux.h"

namespace rdna4dcn {

namespace {

IOLock *gAutoLock = nullptr;
volatile uint32_t gAutoBusy = 0u;
volatile uint32_t gAutoStopReq = 0u;
volatile uint32_t gAutoThreadsAlive = 0u;
rdna4hdmiauto::DualDisplayStateMachine gAutoSm {};
bool gAutoSmInited = false;
char gAutoModeStr[64] = "none";

void ensure_auto_lock() {
	if (gAutoLock) return;
	IOLock *l = IOLockAlloc();
	if (l && !OSCompareAndSwapPtr(nullptr, l, &gAutoLock)) IOLockFree(l);
}

void ensure_sm_inited_locked() {
	if (!gAutoSmInited) {
		gAutoSm.init(dualDisplayLatchedOn());
		gAutoSmInited = true;
	}
}

void format_mode_string(const rdna4hdmiauto::HdmiNegotiatedMode &mode, char out[64]) {
	if (!mode.ok) {
		strlcpy(out, "none", 64u);
		return;
	}
	const uint32_t hz = (mode.timing.refreshMilliHz() + 500u) / 1000u;
	snprintf(out, 64u, "%ux%u@%uHz (8bpc SDR %s)",
	         mode.timing.width, mode.timing.height, hz,
	         mode.isHdmiMode ? "HDMI-TMDS" : "DVI-TMDS");
}

void publish_sm_properties(GarnetDriver *owner) {
	if (!owner) return;
	bool enabled = false;
	const char *st = "off";
	const char *rs = "disabled";
	char modeBuf[64] {};
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		enabled = gAutoSm.enabled;
		st = rdna4hdmiauto::state_name(gAutoSm.state);
		rs = rdna4hdmiauto::reason_name(gAutoSm.reason);
		strlcpy(modeBuf, gAutoModeStr, sizeof(modeBuf));
		IOLockUnlock(gAutoLock);
	} else {
		enabled = dualDisplayLatchedOn();
		st = enabled ? "unplugged" : "off";
		rs = enabled ? "unplugged" : "disabled";
		strlcpy(modeBuf, "none", sizeof(modeBuf));
	}
	GarnetDisplayNub::publishDualDisplayProperties(owner, enabled, st, modeBuf, rs);
}

uint32_t read_hpd_sense_ro(uint32_t hpd) {
	if (hpd >= rdna4hpd::kMaxHpdPins || !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) {
		return 0u;
	}
	return dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(hpd));
}

bool read_primary_output_ro(uint32_t primaryOtg, rdna4aux::ActiveOutput *out) {
	if (!out || !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) return false;
	struct RoCtx {
		amdgpu::DeviceContext *dev;
		uint32_t seg2;
	} ro { gDcn.dev, gDcn.seg[2] };
	rdna4aux::Io io {};
	io.cookie = &ro;
	io.read = [](void *c, uint32_t seg2Off) -> uint32_t {
		const auto *r = static_cast<const RoCtx *>(c);
		const uint32_t absDw = r->seg2 + seg2Off;
		if (!r->dev || !r->dev->rmmio || absDw >= (r->dev->rmmioSize / 4u)) return 0xFFFFFFFFu;
		return amdgpu::RREG32(*r->dev, absDw);
	};
	*out = rdna4aux::detectOutputForOtg(io, primaryOtg);
	return out->found;
}

bool run_disp2_op(uint32_t op, uint32_t inst, amdgpu::BringupContext *ctx) {
	uint64_t out[13] {};
	const uint64_t arg = rdna4d2_arg_i(op, inst);
	const uint32_t st = disp2(arg, out, 13u, ctx);
	if (st != RDNA4D2_OK) {
		RDNA4LOG("dual-display: disp2 %s (inst %u) failed: %u (%s)",
		         rdna4d2_op_name(op), inst, st, rdna4d2_status_name(st));
		return false;
	}
	return true;
}

// Execute the bounded secondary HDMI bringup routed through dcn_multihead.cpp
// (dynamic pipe/CRB/ODM allocation) and dcn_hdmi_modeset.cpp (generic TMDS/FRL
// timing, SCDC, and InfoFrame programming), publishing an ABI 3 dynamic nub
// (or ABI 2 when matched to a held legacy disp2 profile).
rdna4hdmiauto::Reason bringup_route(GarnetDriver *owner,
                                    const rdna4hdmiauto::SecondaryRoute &route,
                                    const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                    const rdna4hdmiauto::ScdcProbe &scdc,
                                    const rdna4multi::MultiHeadPlan &mhPlan,
                                    const uint8_t edid[256],
                                    uint32_t edidLen) {
	amdgpu::BringupContext *ctx = owner ? owner->bringupContext() : nullptr;
	if (!ctx) return rdna4hdmiauto::Reason::PrimaryNotReady;

	const rdna4multi::PipeTuple *secPipe = nullptr;
	for (uint32_t i = 0u; i < mhPlan.displayCount; ++i) {
		if (mhPlan.displays[i].active && mhPlan.displays[i].displayId == 2u) {
			secPipe = &mhPlan.displays[i];
			break;
		}
	}
	if (!secPipe) return rdna4hdmiauto::Reason::PipeBringupFailed;

	// If an existing held disp2 plane is already active on this instance (HPD replug), wake via DPMS.
	if (route.disp2Inst != 0u && disp2HeldInst(route.disp2Inst)) {
		(void)GarnetDisplayNub::setSecondaryPower(route.disp2Inst, true);
		const uint32_t pubSt = GarnetDisplayNub::autoPublishSecondary(owner, route.disp2Inst, edid);
		return (pubSt == rdna4fb::kOk) ? rdna4hdmiauto::Reason::Ok : rdna4hdmiauto::Reason::NubPublishFailed;
	}

	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		return rdna4hdmiauto::Reason::Busy;
	}

	// 1. Program multi-head CRB/DET budget from dcn_multihead.cpp.
	const rdna4det::Status crbSt = applyMultiHeadCrbPlan(owner, mhPlan);
	if (crbSt != rdna4det::kOk) {
		RDNA4LOG("dual-display: applyMultiHeadCrbPlan failed (status=%u)", static_cast<unsigned>(crbSt));
		return rdna4hdmiauto::Reason::CrbBudgetInsufficient;
	}

	// 2. Plan generic HDMI transport (TMDS <=340 MHz, TMDS >340 MHz + SCDC, or FRL if opt-in).
	const rdna4hdmi::HdmiModePlan hdmiPlan = planHdmiRuntimeMode(
	    mode.timing, mode.caps, scdc, mode.bpc, /*hdr10=*/false, /*dscBppX16=*/0u);
	if (hdmiPlan.status != rdna4hdmi::HdmiPlanStatus::Ok) {
		RDNA4LOG("dual-display: planHdmiRuntimeMode rejected %ux%u@%ukHz (status=%u)",
		         mode.timing.width, mode.timing.height, mode.pixelClockKhz,
		         static_cast<unsigned>(hdmiPlan.status));
		return (hdmiPlan.status == rdna4hdmi::HdmiPlanStatus::FrlDisabled ||
		        hdmiPlan.status == rdna4hdmi::HdmiPlanStatus::FrlNotSupportedBySink)
		           ? rdna4hdmiauto::Reason::FrlUnsupported
		           : rdna4hdmiauto::Reason::NoSafeMode;
	}

	// 3. Apply generic HDMI modeset via dcn_hdmi_modeset.cpp on the dynamically allocated pipe.
	rdna4hdmi::HdmiRoute hRoute {};
	hRoute.otg = secPipe->otg;
	hRoute.dig = secPipe->dig;
	hRoute.link = route.link;
	hRoute.hpd = route.hpd;
	hRoute.ddcLine = route.ddcLine;
	hRoute.pllIdx = route.pll;

	rdna4hdmi::HdmiPriorLink prior {};
	prior.transport = mode.isHdmiMode ? rdna4hdmi::HdmiTransport::HdmiTmds : rdna4hdmi::HdmiTransport::DviTmds;
	prior.pixelClockKhz = mode.pixelClockKhz;
	prior.bpc = mode.bpc;
	prior.scdcPresent = mode.caps.scdcPresent;

	rdna4hdmi::AviInfoParams avi {};
	avi.encoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
	avi.colorimetry = rdna4hdmi::HdmiColorimetry::Bt709;
	avi.quantRange = rdna4hdmi::HdmiQuantRange::Full;

	const rdna4hdmi::HdmiSwitchResult sw =
	    switchHdmiRefreshRate(owner, hRoute, mode.timing, hdmiPlan, prior, avi, nullptr);
	if (sw.status != rdna4hdmi::HdmiSwitchStatus::Ok) {
		return (sw.status == rdna4hdmi::HdmiSwitchStatus::ClockDmubFailed)
		           ? rdna4hdmiauto::Reason::DmubFailed
		           : rdna4hdmiauto::Reason::PipeBringupFailed;
	}

	// 4. Arm and hold the secondary scanout plane and publish ABI 3 dynamic geometry nub.
	const uint32_t planeInst = (route.disp2Inst != 0u) ? route.disp2Inst : RDNA4D2_INST_MONB;
	bool planeUp = false;
	if (!disp2HeldInst(planeInst)) {
		if (!run_disp2_op(RDNA4D2_OP_PLANE, planeInst, ctx)) return rdna4hdmiauto::Reason::PipeBringupFailed;
		planeUp = true;
		if (!run_disp2_op(RDNA4D2_OP_SHOW, planeInst, ctx) ||
		    !run_disp2_op(RDNA4D2_OP_FBHOLD, planeInst, ctx)) {
			if (planeUp && !disp2HeldInst(planeInst)) (void)run_disp2_op(RDNA4D2_OP_PLANEOFF, planeInst, ctx);
			return rdna4hdmiauto::Reason::PipeBringupFailed;
		}
	}

	GarnetDispGeom dynGeom {};
	const uint64_t hTot = static_cast<uint64_t>(mode.timing.width) + mode.timing.hBlank;
	const uint64_t vTot = static_cast<uint64_t>(mode.timing.height) + mode.timing.vBlank;
	const uint64_t pixHz = mode.timing.pixelClockHz;
	dynGeom.index = (planeInst == RDNA4D2_INST_MONA) ? GARNET_DISPA_INDEX : GARNET_DISP_INDEX;
	dynGeom.inst = planeInst;
	dynGeom.otg = secPipe->otg;
	dynGeom.ddcLine = route.ddcLine;
	dynGeom.w = mode.timing.width;
	dynGeom.h = mode.timing.height;
	dynGeom.pitchBytes = mode.timing.width * 4u;
	dynGeom.fmt = GARNET_DISP_FMT_ARGB8888;
	dynGeom.pixHz = pixHz;
	dynGeom.refresh1616 = (hTot && vTot) ? static_cast<uint32_t>((pixHz << 16) / (hTot * vTot)) : (60u << 16);
	dynGeom.aperLen = static_cast<uint64_t>(dynGeom.pitchBytes) * dynGeom.h;

	const uint32_t pubSt = GarnetDisplayNub::autoPublishSecondaryDynamic(owner, dynGeom, edid, edidLen);
	if (pubSt != rdna4fb::kOk) {
		return rdna4hdmiauto::Reason::NubPublishFailed;
	}
	RDNA4LOG("dual-display: HDMI secondary ACTIVE on OTG%u DIG%u DDC%u (%ux%u@%ukHz, 8bpc SDR, ABI 3)",
	         secPipe->otg, secPipe->dig, route.ddcLine,
	         mode.timing.width, mode.timing.height, mode.pixelClockKhz);
	return rdna4hdmiauto::Reason::Ok;
}

void run_probe_and_bringup(GarnetDriver *owner, bool isHpdReprobe) {
	if (!owner) return;
	ensure_auto_lock();
	if (!dualDisplayLatchedOn()) {
		publish_sm_properties(owner);
		return;
	}
	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return;
	}
	if (__atomic_exchange_n(&gAutoBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
		return;
	}
	if (isHpdReprobe && gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		const bool due = gAutoSm.poll_reprobe_due(now_ns() / 1000000ULL);
		IOLockUnlock(gAutoLock);
		if (!due) {
			__atomic_store_n(&gAutoBusy, 0u, __ATOMIC_RELEASE);
			return;
		}
	}

	do {
		if (bind(owner) != 0u) {
			IOLockLock(gAutoLock);
			ensure_sm_inited_locked();
			gAutoSm.complete_probe({}, {}, false, false, rdna4hdmiauto::Reason::PrimaryNotReady);
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
			IOLockUnlock(gAutoLock);
			break;
		}

		const uint32_t primaryOtg = garnet_primary_fb_active_otg();
		rdna4aux::ActiveOutput priOut {};
		const bool priFound = read_primary_output_ro(primaryOtg, &priOut);
		const uint32_t priDig  = priFound ? priOut.dig : 0xFFu;
		const uint32_t priLink = priFound ? ((priOut.link < 4u) ? priOut.link : priOut.dig) : 0xFFu;
		const uint32_t priHpd  = priFound ? priOut.hpd : 0xFFu;

		// Dynamically enumerate all non-primary candidate ports (0..3) rather than locking to 2 fixed monitors.
		rdna4hdmiauto::SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t routeCount =
		    rdna4hdmiauto::build_secondary_routes(primaryOtg, priDig, priLink, priHpd, routes);

		bool anyConnected = false;
		bool broughtUp = false;
		rdna4hdmiauto::Reason lastFail = rdna4hdmiauto::Reason::Unplugged;
		rdna4hdmiauto::SecondaryRoute chosenRoute {};
		rdna4hdmiauto::HdmiNegotiatedMode chosenMode {};

		for (uint32_t idx = 0u; idx < routeCount; ++idx) {
			if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) break;
			const auto &cand = routes[idx];
			if (rdna4hdmiauto::route_conflicts_primary(cand, primaryOtg, priDig, priLink, priHpd)) {
				lastFail = rdna4hdmiauto::Reason::PrimaryCollision;
				continue;
			}
			const uint32_t hpdReg = read_hpd_sense_ro(cand.hpd);
			if (!rdna4hpd::hpd_sense_connected(hpdReg)) continue;
			anyConnected = true;

			if (!isHpdReprobe) {
				IOLockLock(gAutoLock);
				ensure_sm_inited_locked();
				(void)gAutoSm.begin_boot_probe(/*primaryReady=*/true, /*hpdHigh=*/true);
				IOLockUnlock(gAutoLock);
				publish_sm_properties(owner);
			}

			// 1. Read EDID blocks 0+1 over DC_I2C.
			uint8_t edid[256] {};
			const uint32_t es = fbEdid(cand.ddcLine, edid);
			if (es != RDNA4DR_OK || !rdna4edidmodes::baseBlockValid(edid)) {
				RDNA4LOG("dual-display: DDC%u EDID read failed (status %u)", cand.ddcLine, es);
				lastFail = rdna4hdmiauto::Reason::BadEdid;
				continue;
			}
			uint32_t edidLen = GARNET_DISP_EDID_BYTES;
			if (edid[126] == 0u) {
				bzero(edid + 128u, 128u);
				edidLen = 128u;
			}

			// 2. Read-only SCDC sink version probe (optional for HDMI 1.4/DVI; required >340 MHz).
			rdna4hdmiauto::ScdcProbe scdc {};
			scdc.attempted = true;
			uint64_t scdcOut[13] {};
			const uint64_t scdcArg = static_cast<uint64_t>(cand.ddcLine) |
			                         (static_cast<uint64_t>(RDNA4DR_SCDC_SINK_VERSION) << 8) | (1ULL << 16);
			if (scdcRead(scdcArg, scdcOut, 13u) == RDNA4DR_OK) {
				uint8_t scdcBytes[RDNA4DR_SCDC_LEN_MAX] {};
				rdna4dr_scdc_extract(scdcOut, scdcBytes);
				scdc.readable = true;
				scdc.sinkVersion = scdcBytes[0];
			}

			// 3. Negotiate best safe HDMI TMDS/DVI mode dynamically (no ABI 2 resolution lock-in).
			const rdna4hdmiauto::HdmiNegotiatedMode mode =
			    rdna4hdmiauto::probe_and_select_hdmi_mode(edid, edidLen, scdc, /*preferAbi2Profile=*/false);
			if (!mode.ok) {
				RDNA4LOG("dual-display: DDC%u no safe HDMI mode (%s)",
				         cand.ddcLine, rdna4hdmiauto::reason_name(mode.reason));
				lastFail = mode.reason;
				continue;
			}

			// 4. Plan dynamic 2-head pipe/CRB topology through dcn_multihead.cpp.
			const uint32_t priDetRaw = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4det::kSeg2Det0Ctrl + primaryOtg);
			const uint32_t compRaw   = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4det::kSeg2CompbufCtrl);
			if (!rdna4hdmiauto::det0_compatible_for_secondary(priDetRaw, compRaw,
			                                                  rdna4hdmiauto::kMinSecondaryDetSegs,
			                                                  rdna4hdmiauto::kMinPrimaryDetSegs)) {
				RDNA4LOG("dual-display: CRB/DET budget incompatible (priDet=%#010x compbuf=%#010x); keeping primary DP isolated",
				         priDetRaw, compRaw);
				lastFail = rdna4hdmiauto::Reason::CrbBudgetInsufficient;
				continue;
			}
			const uint32_t priCur = (priDetRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
			const uint32_t compEff = ((compRaw & rdna4det::kDetSizeMask) > ((compRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift))
			                             ? (compRaw & rdna4det::kDetSizeMask)
			                             : ((compRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift);

			rdna4multi::DisplayRequest reqs[rdna4multi::kMaxDisplays] {};
			reqs[0].active = true;
			reqs[0].displayId = 1u;
			reqs[0].dig = (priDig < 4u) ? priDig : rdna4multi::kPipeNone;
			reqs[0].hpd = (priHpd < 4u) ? priHpd : 0u;
			reqs[0].preferredOtg = primaryOtg;
			reqs[0].pinnedPrimary = true;
			reqs[0].isDp = true;
			reqs[0].width = 1920u;
			reqs[0].height = 1080u;
			reqs[0].hTotal = 2200u;
			reqs[0].vTotal = 1125u;
			reqs[0].pixelClockKhz = 148500u;
			reqs[0].bpc = 8u;
			reqs[0].hasDmlDet = true;
			reqs[0].dmlDetSegs[0] = priCur;

			reqs[1].active = true;
			reqs[1].displayId = 2u;
			reqs[1].dig = cand.dig;
			reqs[1].hpd = cand.hpd;
			reqs[1].preferredOtg = cand.otg;
			reqs[1].pinnedPrimary = false;
			reqs[1].isDp = false;
			reqs[1].width = mode.timing.width;
			reqs[1].height = mode.timing.height;
			reqs[1].hTotal = mode.timing.width + mode.timing.hBlank;
			reqs[1].vTotal = mode.timing.height + mode.timing.vBlank;
			reqs[1].pixelClockKhz = mode.pixelClockKhz;
			reqs[1].bpc = mode.bpc;
			reqs[1].hasDmlDet = true;
			reqs[1].dmlDetSegs[0] = rdna4hdmiauto::kMinSecondaryDetSegs;

			const rdna4multi::MultiHeadPlan mhPlan =
			    planMultiHeadTopology(owner, reqs, 2u, /*maxDispClkKhz=*/0u, /*maxDppClkKhz=*/0u, compEff);
			if (mhPlan.status != rdna4multi::AllocStatus::Ok) {
				RDNA4LOG("dual-display: planMultiHeadTopology rejected DDC%u %ux%u@%ukHz (%s)",
				         cand.ddcLine, mode.timing.width, mode.timing.height, mode.pixelClockKhz,
				         rdna4multi::alloc_status_name(mhPlan.status));
				lastFail = (mhPlan.status == rdna4multi::AllocStatus::CrbBudgetExceeded)
				               ? rdna4hdmiauto::Reason::CrbBudgetInsufficient
				               : rdna4hdmiauto::Reason::PipeBringupFailed;
				continue;
			}

			// 5. Execute isolated secondary bringup + ABI 3 dynamic GarnetDisplayNub registration.
			const rdna4hdmiauto::Reason br = bringup_route(owner, cand, mode, scdc, mhPlan, edid, edidLen);
			if (br == rdna4hdmiauto::Reason::Ok) {
				chosenRoute = cand;
				chosenMode = mode;
				broughtUp = true;
				break;
			}
			lastFail = br;
		}

		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		if (broughtUp) {
			gAutoSm.complete_probe(chosenRoute, chosenMode, /*hwBringupOk=*/true, /*nubOk=*/true,
			                       rdna4hdmiauto::Reason::Ok);
			format_mode_string(chosenMode, gAutoModeStr);
		} else if (!anyConnected) {
			(void)gAutoSm.begin_boot_probe(/*primaryReady=*/true, /*hpdHigh=*/false);
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		} else {
			gAutoSm.complete_probe({}, {}, false, false, lastFail);
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		}
		IOLockUnlock(gAutoLock);
	} while (false);

	publish_sm_properties(owner);
	__atomic_store_n(&gAutoBusy, 0u, __ATOMIC_RELEASE);
}

struct AutoThreadArg {
	GarnetDriver *owner;
	uint32_t delayMs;
	bool isHpdReprobe;
};

void auto_worker_main(void *arg, wait_result_t) {
	auto *a = static_cast<AutoThreadArg *>(arg);
	GarnetDriver *owner = a ? a->owner : nullptr;
	const uint32_t delayMs = a ? a->delayMs : 0u;
	const bool isReprobe = a ? a->isHpdReprobe : false;
	if (a) IOFree(a, sizeof(AutoThreadArg));

	for (uint32_t waited = 0u; waited < delayMs; waited += 10u) {
		if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) break;
		IOSleep(10);
	}
	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) == 0u && owner) {
		run_probe_and_bringup(owner, isReprobe);
	}
	if (owner) owner->release();
	__atomic_sub_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
}

void spawn_auto_worker(GarnetDriver *owner, uint32_t delayMs, bool isHpdReprobe) {
	if (!owner || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) return;
	auto *a = static_cast<AutoThreadArg *>(IOMalloc(sizeof(AutoThreadArg)));
	if (!a) return;
	owner->retain();
	a->owner = owner;
	a->delayMs = delayMs;
	a->isHpdReprobe = isHpdReprobe;
	__atomic_add_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
	thread_t th = nullptr;
	if (kernel_thread_start(&auto_worker_main, a, &th) != KERN_SUCCESS) {
		__atomic_sub_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
		owner->release();
		IOFree(a, sizeof(AutoThreadArg));
		return;
	}
	thread_deallocate(th);
}

} // namespace

void autoBringupSecondary(GarnetDriver *owner) {
	if (!owner) return;
	ensure_auto_lock();
	if (!dualDisplayLatchedOn()) {
		GarnetDisplayNub::publishDualDisplayProperties(owner, false, "off", "none", "disabled");
		return;
	}
	GarnetDisplayNub::publishDualDisplayProperties(owner, true, "probing", "none", "ok");
	spawn_auto_worker(owner, /*delayMs=*/0u, /*isHpdReprobe=*/false);
}

void autoSecondaryOnHpd(GarnetDriver *owner, uint32_t hpd, bool senseHigh) {
	if (!owner || !dualDisplayLatchedOn() || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) return;
	ensure_auto_lock();
	if (!gAutoLock) return;

	// Never react to primary DP's HPD pin.
	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	rdna4aux::ActiveOutput priOut {};
	if (read_primary_output_ro(primaryOtg, &priOut) && priOut.hpd == hpd) return;

	const uint64_t nowMs = now_ns() / 1000000ULL;
	rdna4hdmiauto::HpdAction act = rdna4hdmiauto::HpdAction::None;
	uint32_t activeInst = 0u;
	uint32_t debounceMs = rdna4hdmiauto::kDefaultHpdDebounceMs;

	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	activeInst = gAutoSm.activeRoute.disp2Inst;
	debounceMs = gAutoSm.debounceMs;
	act = gAutoSm.on_hpd_event(senseHigh, nowMs);
	if (act == rdna4hdmiauto::HpdAction::Teardown) {
		strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
	}
	IOLockUnlock(gAutoLock);

	if (act == rdna4hdmiauto::HpdAction::Teardown && activeInst != 0u) {
		(void)GarnetDisplayNub::setSecondaryPower(activeInst, false);
		publish_sm_properties(owner);
	} else if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		spawn_auto_worker(owner, debounceMs, /*isHpdReprobe=*/true);
	}
}

void autoSecondarySuspendForS3(GarnetDriver *owner) {
	if (!dualDisplayLatchedOn()) return;
	ensure_auto_lock();
	bool needOff = false;
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		needOff = gAutoSm.on_s3_suspend();
		IOLockUnlock(gAutoLock);
	}
	if (needOff) {
		GarnetDisplayNub::suspendSecondaryForS3();
	}
	if (owner) publish_sm_properties(owner);
}

void autoSecondaryResumeFromS3(GarnetDriver *owner) {
	if (!owner || !dualDisplayLatchedOn()) return;
	ensure_auto_lock();
	if (!gAutoLock) return;

	bool anyHpdHigh = false;
	uint32_t activeInst = 0u;
	uint32_t debounceMs = rdna4hdmiauto::kDefaultHpdDebounceMs;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	activeInst = gAutoSm.activeRoute.disp2Inst;
	const uint32_t activeHpd = gAutoSm.activeRoute.hpd;
	debounceMs = gAutoSm.debounceMs;
	IOLockUnlock(gAutoLock);

	if (activeInst != 0u) {
		anyHpdHigh = rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(activeHpd));
	} else {
		const uint32_t primaryOtg = garnet_primary_fb_active_otg();
		rdna4aux::ActiveOutput priOut {};
		const uint32_t priHpd = read_primary_output_ro(primaryOtg, &priOut) ? priOut.hpd : 0xFFu;
		for (uint32_t h = 0u; h < 4u; ++h) {
			if (h == priHpd) continue;
			if (rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(h))) {
				anyHpdHigh = true;
				break;
			}
		}
	}

	const uint64_t nowMs = now_ns() / 1000000ULL;
	rdna4hdmiauto::HpdAction act = rdna4hdmiauto::HpdAction::None;
	IOLockLock(gAutoLock);
	act = gAutoSm.on_s3_resume(anyHpdHigh, nowMs);
	IOLockUnlock(gAutoLock);

	if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		GarnetDisplayNub::resumeSecondaryAfterS3();
		spawn_auto_worker(owner, debounceMs, /*isHpdReprobe=*/true);
	} else {
		publish_sm_properties(owner);
	}
}

bool autoSecondaryIsActive() {
	if (!dualDisplayLatchedOn() || !gAutoLock) return false;
	bool active = false;
	IOLockLock(gAutoLock);
	if (gAutoSmInited && !gAutoSm.s3Suspended) {
		active = (gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active ||
		          gAutoSm.state == rdna4hdmiauto::DualDisplayState::Probing);
	}
	IOLockUnlock(gAutoLock);
	return active;
}

void autoSecondaryShutdown() {
	__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
	while (__atomic_load_n(&gAutoThreadsAlive, __ATOMIC_ACQUIRE) != 0u) {
		IOSleep(1);
	}
}

} // namespace rdna4dcn
