// dcn41_hdmi_auto.cpp: Automatic experimental DP + HDMI simultaneous dual-display bringup,
// HPD hotplug/re-probe, and S3 suspend/resume lifecycle (behind garnet-dual-display=1, default OFF).
#include "dcn_internal.hpp"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn_hdmi_modeset.h"
#include "dcn_multihead.h"
#include "GarnetPrimaryFramebuffer.hpp"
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

void publish_dual_props(GarnetDriver *owner, bool enabled, const char *state, const char *mode, const char *reason) {
	if (!owner) return;
	owner->setProperty("Garnet,DualDisplayEnabled", enabled);
	owner->setProperty("Garnet,DualDisplayState", state ? state : "off");
	owner->setProperty("Garnet,DualDisplayMode", mode ? mode : "none");
	owner->setProperty("Garnet,DualDisplayReason", reason ? reason : "disabled");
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
	publish_dual_props(owner, enabled, st, modeBuf, rs);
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

// Execute the bounded secondary HDMI bringup routed through dcn_multihead.cpp
// (dynamic pipe/CRB/ODM allocation) and dcn_hdmi_modeset.cpp (generic TMDS/FRL
// timing, SCDC, and InfoFrame programming).
rdna4hdmiauto::Reason bringup_route(GarnetDriver *owner,
                                    const rdna4hdmiauto::SecondaryRoute &route,
                                    const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                    const rdna4hdmiauto::ScdcProbe &scdc,
                                    const rdna4multi::MultiHeadPlan &mhPlan,
                                    const uint8_t /*edid*/[256],
                                    uint32_t /*edidLen*/,
                                    bool *hubpAndNubReadyOut) {
	if (hubpAndNubReadyOut) *hubpAndNubReadyOut = false;
	amdgpu::BringupContext *ctx = owner ? owner->bringupContext() : nullptr;
	if (!ctx) return rdna4hdmiauto::Reason::PrimaryNotReady;

	const rdna4multi::PipeTuple *secPipe = nullptr;
	for (uint32_t i = 0u; i < mhPlan.activeDisplays && i < rdna4multi::kMaxDisplays; ++i) {
		if (mhPlan.heads[i].active && mhPlan.heads[i].displayId == 2u) {
			secPipe = &mhPlan.heads[i];
			break;
		}
	}
	if (!secPipe) return rdna4hdmiauto::Reason::PipeBringupFailed;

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

	// K-P1-8: Do not falsely claim secondary HUBP/nub publication succeeded when
	// no secondary HUBP scanout plane + IOFramebuffer nub has been brought up.
	if (hubpAndNubReadyOut) *hubpAndNubReadyOut = false;
	RDNA4LOG("dual-display: HDMI secondary link trained on OTG%u DIG%u DDC%u (%ux%u@%ukHz, 8bpc SDR), "
	         "awaiting secondary HUBP/nub publication",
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

		// K-P1-8: Capture live primary OTG timing, clock, BPC, and transport for multi-head planning.
		uint32_t priW = 0u, priH = 0u, priHTot = 0u, priVTot = 0u;
		uint64_t priClkHz = 0ULL;
		struct dcn41_otg_timing priRawTiming {};
		struct dcn41_timing_decoded priDecTiming {};
		if (primaryOtg < DCN41_NUM_PIPES &&
		    dcn41_otg_read_timing(&gDcn.d, primaryOtg, &priRawTiming) == DCN41_OK) {
			dcn41_otg_timing_decode(&priRawTiming, &priDecTiming);
			priW    = priDecTiming.h_active;
			priH    = priDecTiming.v_active;
			priHTot = priDecTiming.h_total;
			priVTot = priDecTiming.v_total;
		}
		if (primaryOtg < DCN41_NUM_PIPES && !rdna4lr_dp_clock(&gLr, primaryOtg, &priClkHz)) {
			uint32_t ha = 0u, va = 0u, ht = 0u, vt = 0u, hf = 0u, hs = 0u, vf = 0u, vs = 0u;
			uint64_t liveClk = 0ULL;
			if (liveRaster(&ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &liveClk) != 0u) {
				if (priW == 0u || (ht == priHTot && vt == priVTot)) {
					if (priW == 0u) { priW = ha; priH = va; priHTot = ht; priVTot = vt; }
					priClkHz = liveClk;
				}
			}
		}
		uint8_t priBpc = 8u;
		if (priFound && priOut.isDp && priDig < 4u) {
			const uint32_t pf = dcn_rreg(
			    &gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dp0PixelFormat + priDig * rdna4modeset::kSeg2DigStride);
			if (pf != 0xFFFFFFFFu) {
				priBpc = rdna4modeset::decodeDpPixelFormatBpc(pf);
			}
		}
		const rdna4hdmiauto::PrimaryLiveTiming priLive = rdna4hdmiauto::normalize_primary_live_timing(
		    priFound ? priOut.isDp : true, priW, priH, priHTot, priVTot, priClkHz, priBpc);

		// Dynamically enumerate all non-primary candidate ports (0..3) rather than locking to 2 fixed monitors.
		rdna4hdmiauto::SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t routeCount =
		    rdna4hdmiauto::build_secondary_routes(primaryOtg, priDig, priLink, priHpd, routes);

		bool anyConnected = false;
		bool broughtUp = false;
		bool hubpAndNubReady = false;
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
			const uint32_t es = dcn_ddc_edid_read(cand.ddcLine, edid);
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
			reqs[0].isDp = priLive.isDp;
			reqs[0].width = priLive.width;
			reqs[0].height = priLive.height;
			reqs[0].hTotal = priLive.hTotal;
			reqs[0].vTotal = priLive.vTotal;
			reqs[0].pixelClockKhz = priLive.pixelClockKhz;
			reqs[0].bpc = priLive.bpc;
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

			// 5. Execute isolated secondary bringup; only report Active if HUBP + nub both succeeded.
			bool routeNubOk = false;
			const rdna4hdmiauto::Reason br =
			    bringup_route(owner, cand, mode, scdc, mhPlan, edid, edidLen, &routeNubOk);
			if (br == rdna4hdmiauto::Reason::Ok) {
				chosenRoute = cand;
				chosenMode = mode;
				broughtUp = true;
				hubpAndNubReady = routeNubOk;
				break;
			}
			lastFail = br;
		}

		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		if (broughtUp) {
			const rdna4hdmiauto::Reason finalReason =
			    hubpAndNubReady ? rdna4hdmiauto::Reason::Ok : rdna4hdmiauto::Reason::NubPublishFailed;
			gAutoSm.complete_probe(chosenRoute, chosenMode, /*hwBringupOk=*/true,
			                       /*nubOk=*/hubpAndNubReady, finalReason);
			if (gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active) {
				format_mode_string(chosenMode, gAutoModeStr);
			} else {
				strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
			}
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
		publish_dual_props(owner, false, "off", "none", "disabled");
		return;
	}
	publish_dual_props(owner, true, "probing", "none", "ok");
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
	uint32_t debounceMs = rdna4hdmiauto::kDefaultHpdDebounceMs;

	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	debounceMs = gAutoSm.debounceMs;
	act = gAutoSm.on_hpd_event(senseHigh, nowMs);
	if (act == rdna4hdmiauto::HpdAction::Teardown) {
		strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
	}
	IOLockUnlock(gAutoLock);

	if (act == rdna4hdmiauto::HpdAction::Teardown) {
		publish_sm_properties(owner);
	} else if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		spawn_auto_worker(owner, debounceMs, /*isHpdReprobe=*/true);
	}
}

void autoSecondarySuspendForS3(GarnetDriver *owner) {
	if (!dualDisplayLatchedOn()) return;
	ensure_auto_lock();
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		(void)gAutoSm.on_s3_suspend();
		IOLockUnlock(gAutoLock);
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
