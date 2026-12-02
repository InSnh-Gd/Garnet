// dcn41_hdmi_auto.cpp: Automatic experimental DP + HDMI simultaneous dual-display bringup,
// HPD hotplug/re-probe, and S3 suspend/resume lifecycle (behind garnet-dual-display=1, default OFF).
#include "dcn_internal.hpp"
#include "dcn41_hdmi_auto_pure.h"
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

bool send_dmub_tpl(uint32_t tplId) {
	uint64_t out[13] {};
	const uint32_t st = dmubSend(rdna4dm_tpl_arg(tplId), out, 13u);
	if (st != RDNA4DR_OK) {
		RDNA4LOG("dual-display: dmubSend tpl %u failed: %u (%s)", tplId, st, rdna4dr_status_name(st));
		return false;
	}
	return true;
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

// Execute the bounded secondary HDMI bringup on a single isolated route.
// Any failure rolls back the secondary pipe cleanly while leaving primary DP untouched.
rdna4hdmiauto::Reason bringup_route(GarnetDriver *owner,
                                    const rdna4hdmiauto::SecondaryRoute &route,
                                    const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                    const uint8_t edid[256]) {
	amdgpu::BringupContext *ctx = owner ? owner->bringupContext() : nullptr;
	if (!ctx) return rdna4hdmiauto::Reason::PrimaryNotReady;

	const bool isMonB = (route.disp2Inst == RDNA4D2_INST_MONB);
	const uint32_t tplPclkOn   = isMonB ? RDNA4DM_TPL_PCLK_OTG2_1440_ON    : RDNA4DM_TPL_PCLK_OTG1_ON;
	const uint32_t tplPclkOff  = isMonB ? RDNA4DM_TPL_PCLK_OTG2_OFF        : RDNA4DM_TPL_PCLK_OTG1_OFF;
	const uint32_t tplPhyEn    = isMonB ? RDNA4DM_TPL_PHYD_ENABLE_DVI_1440 : RDNA4DM_TPL_PHYC_ENABLE_DVI;
	const uint32_t tplPhyDis   = isMonB ? RDNA4DM_TPL_PHYD_DISABLE         : RDNA4DM_TPL_PHYC_DISABLE;
	const uint32_t tplDigSetup = isMonB ? RDNA4DM_TPL_DIGD_SETUP_DVI_1440  : RDNA4DM_TPL_DIGC_SETUP_DVI;
	const uint32_t opTiming    = isMonB ? RDNA4D2_OP_TIMING1440            : RDNA4D2_OP_TIMING;

	// If this instance's plane is already HELD (e.g., HPD replug after boot), wake via DPMS and ensure nub exists.
	if (disp2HeldInst(route.disp2Inst)) {
		(void)GarnetDisplayNub::setSecondaryPower(route.disp2Inst, true);
		const uint32_t pubSt = GarnetDisplayNub::autoPublishSecondary(owner, route.disp2Inst, edid);
		return (pubSt == rdna4fb::kOk) ? rdna4hdmiauto::Reason::Ok : rdna4hdmiauto::Reason::NubPublishFailed;
	}

	bool pclkUp = false;
	bool phyUp = false;
	bool pipeUp = false;
	bool planeUp = false;
	rdna4hdmiauto::Reason fail = rdna4hdmiauto::Reason::Ok;

	do {
		if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
			fail = rdna4hdmiauto::Reason::Busy;
			break;
		}
		if (!send_dmub_tpl(tplPclkOn)) { fail = rdna4hdmiauto::Reason::DmubFailed; break; }
		pclkUp = true;

		if (!send_dmub_tpl(tplPhyEn)) { fail = rdna4hdmiauto::Reason::DmubFailed; break; }
		phyUp = true;

		if (!run_disp2_op(opTiming, route.disp2Inst, ctx)) { fail = rdna4hdmiauto::Reason::PipeBringupFailed; break; }
		pipeUp = true;

		if (!run_disp2_op(RDNA4D2_OP_CONNECT, route.disp2Inst, ctx)) { fail = rdna4hdmiauto::Reason::PipeBringupFailed; break; }
		if (!send_dmub_tpl(tplDigSetup)) { fail = rdna4hdmiauto::Reason::DmubFailed; break; }
		if (!run_disp2_op(RDNA4D2_OP_PLANE, route.disp2Inst, ctx)) { fail = rdna4hdmiauto::Reason::PipeBringupFailed; break; }
		planeUp = true;

		if (!run_disp2_op(RDNA4D2_OP_SHOW, route.disp2Inst, ctx)) { fail = rdna4hdmiauto::Reason::PipeBringupFailed; break; }
		if (!run_disp2_op(RDNA4D2_OP_FBHOLD, route.disp2Inst, ctx)) { fail = rdna4hdmiauto::Reason::PipeBringupFailed; break; }

		const uint32_t pubSt = GarnetDisplayNub::autoPublishSecondary(owner, route.disp2Inst, edid);
		if (pubSt != rdna4fb::kOk) {
			fail = rdna4hdmiauto::Reason::NubPublishFailed;
			break;
		}
		RDNA4LOG("dual-display: HDMI secondary ACTIVE on inst %u OTG%u DIG%u (%ux%u@%ukHz, 8bpc SDR)",
		         route.disp2Inst, route.otg, route.dig, mode.timing.width, mode.timing.height, mode.pixelClockKhz);
		return rdna4hdmiauto::Reason::Ok;
	} while (false);

	// Bounded rollback on failure: only tear down un-held secondary state; never touch primary DP.
	if (!disp2HeldInst(route.disp2Inst)) {
		if (planeUp) (void)run_disp2_op(RDNA4D2_OP_PLANEOFF, route.disp2Inst, ctx);
		if (pipeUp)  (void)run_disp2_op(RDNA4D2_OP_OFF, route.disp2Inst, ctx);
		if (phyUp)   (void)send_dmub_tpl(tplPhyDis);
		if (pclkUp)  (void)send_dmub_tpl(tplPclkOff);
	}
	return fail;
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

		// Secondary HDMI routes mapped to ABI 2 nub profiles (never colliding with primary DP).
		const rdna4hdmiauto::SecondaryRoute kRoutes[2] = {
			// inst 2 -> display index 1: OTG2 / DIG3 / UNIPHY_D / PLL3 / HPD3 (1-based 4) / DDC3
			{ 2u, 3u, 3u, 3u, 3u, GARNET_DISP_DDC_LINE,  RDNA4D2_INST_MONB },
			// inst 1 -> display index 2: OTG1 / DIG2 / UNIPHY_C / PLL2 / HPD2 (1-based 3) / DDC2
			{ 1u, 2u, 2u, 2u, 2u, GARNET_DISPA_DDC_LINE, RDNA4D2_INST_MONA },
		};

		bool anyConnected = false;
		bool broughtUp = false;
		rdna4hdmiauto::Reason lastFail = rdna4hdmiauto::Reason::Unplugged;
		rdna4hdmiauto::SecondaryRoute chosenRoute {};
		rdna4hdmiauto::HdmiNegotiatedMode chosenMode {};

		for (unsigned idx = 0u; idx < 2u; ++idx) {
			if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) break;
			const auto &cand = kRoutes[idx];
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
			if (edid[126] == 0u) {
				bzero(edid + 128u, 128u);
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

			// 3. Negotiate conservative 8-bit SDR RGB 4:4:4 TMDS mode.
			const rdna4hdmiauto::HdmiNegotiatedMode mode =
			    rdna4hdmiauto::probe_and_select_hdmi_mode(edid, sizeof(edid), scdc, /*preferAbi2Profile=*/true);
			if (!mode.ok) {
				RDNA4LOG("dual-display: DDC%u no safe HDMI TMDS mode (%s)",
				         cand.ddcLine, rdna4hdmiauto::reason_name(mode.reason));
				lastFail = mode.reason;
				continue;
			}

			// 4. Verify live CRB/DET budget so primary DP never starves.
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
			rdna4hdmiauto::DualCrbRequest crbReq {};
			crbReq.primaryPipe = primaryOtg;
			crbReq.secondaryPipe = cand.otg;
			crbReq.compbufSegs = compEff;
			crbReq.primaryMinSegs = priCur;
			crbReq.primaryPreferredSegs = priCur;
			crbReq.secondaryMinSegs = rdna4hdmiauto::kMinSecondaryDetSegs;
			crbReq.secondaryPreferredSegs = rdna4hdmiauto::kMinSecondaryDetSegs;
			if (!rdna4hdmiauto::arbitrate_dual_display_crb(crbReq).ok) {
				lastFail = rdna4hdmiauto::Reason::CrbBudgetInsufficient;
				continue;
			}

			// 5. Match current ABI 2 GarnetDisplayOps geometry for GarnetAccel.kext compatibility.
			const uint32_t wantAbiIdx = (cand.disp2Inst == RDNA4D2_INST_MONB) ? 1u : 2u;
			if (mode.matchedAbi2Index != wantAbiIdx) {
				RDNA4LOG("dual-display: DDC%u negotiated %ux%u@%ukHz does not match ABI2 slot %u; failing closed to protect primary DP",
				         cand.ddcLine, mode.timing.width, mode.timing.height, mode.pixelClockKhz, wantAbiIdx);
				lastFail = rdna4hdmiauto::Reason::NoSafeMode;
				continue;
			}

			// 6. Execute isolated secondary bringup + GarnetDisplayNub registration.
			const rdna4hdmiauto::Reason br = bringup_route(owner, cand, mode, edid);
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
		anyHpdHigh = rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(3u)) ||
		             rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(2u));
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
