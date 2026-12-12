// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_hdmi_auto.cpp: Automatic AtomBIOS-routed secondary DP/HDMI display
// bringup, secondary scanout plane + GarnetDisplayNub publication, HPD hotplug,
// and S3 suspend/resume lifecycle (default ON; garnet-dual-display=0 disables).
#include "dcn41_hdmi_auto.h"
#include "dcn_internal.hpp"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn41_hpd_pure.h"
#include "dcn_hdmi_modeset.h"
#include "dcn_multihead.h"
#include "dcn_scanout_mt.h"
#include "dcn_secondary_plane.h"
#include "GarnetDisplayNub.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "amd/native_disp.h"
#include "amd/smu_dal.h"
#include "dp_edid_aux.h"

namespace rdna4dcn {

namespace {

struct ActiveSecondarySlot {
	bool                              active { false };
	uint32_t                          displayIndex { 0u };
	uint32_t                          otg { 0xFFFFFFFFu };
	uint32_t                          hubp { 0xFFFFFFFFu };
	rdna4hdmiauto::SecondaryRoute     route {};
	rdna4hdmiauto::HdmiNegotiatedMode mode {};
	uint8_t                           trainedRate { 0u };
	rdna4_agdc_port_state             agdcState {};
};

constexpr uint32_t kMaxSecondarySlots = GARNET_DISP_INDEX_MAX;

IOLock *gAutoLock = nullptr;
volatile uint32_t gAutoStopReq = 0u;
volatile uint32_t gAutoThreadsAlive = 0u;
rdna4hdmiauto::DualDisplayStateMachine gAutoSm {};
bool gAutoSmInited = false;
char gAutoModeStr[64] = "none";
ActiveSecondarySlot gActiveSlots[kMaxSecondarySlots] {};
bool gAutoWorkerRunning = false;
bool gAutoTeardownPending = false;
uint32_t gPendingTeardownHpdMask = 0u;
bool gAutoTeardownInProgress = false;
bool gAutoBootProbePending = false;
bool gAutoReprobePending = false;
bool gAutoCheckLinkPending = false;
uint32_t gPendingCheckLinkHpdMask = 0u;

uint32_t count_active_slots_locked() {
	uint32_t n = 0u;
	for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
		if (gActiveSlots[i].active) ++n;
	}
	return n;
}

bool find_active_slot_by_hpd_locked(uint32_t hpd, uint32_t *slotIdxOut = nullptr) {
	for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
		if (gActiveSlots[i].active && gActiveSlots[i].route.hpd == hpd) {
			if (slotIdxOut) *slotIdxOut = i;
			return true;
		}
	}
	return false;
}

void format_active_summary_locked() {
	uint32_t n = 0u;
	const ActiveSecondarySlot *first = nullptr;
	for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
		if (gActiveSlots[i].active) {
			if (!first) first = &gActiveSlots[i];
			++n;
		}
	}
	if (!first || !first->mode.ok) {
		strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		return;
	}
	const uint32_t hz = (first->mode.timing.refreshMilliHz() + 500u) / 1000u;
	const char *transport = first->mode.isDp ? "DP" : (first->mode.isHdmiMode ? "HDMI-TMDS" : "DVI-TMDS");
	if (n == 1u) {
		snprintf(gAutoModeStr, sizeof(gAutoModeStr), "%ux%u@%uHz (%ubpc SDR %s)",
		         first->mode.timing.width, first->mode.timing.height, hz,
		         static_cast<unsigned>(first->mode.bpc ? first->mode.bpc : 8u), transport);
	} else {
		snprintf(gAutoModeStr, sizeof(gAutoModeStr), "%u secondary (%ux%u@%uHz %s+)",
		         n, first->mode.timing.width, first->mode.timing.height, hz, transport);
	}
}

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

// ---- Allowlist-enforced hardware callbacks for secondary DP AUX + link bringup ----

struct SecDpLeaseHolder {
	uint64_t token { 0ull };

	bool ensure() {
		if (token != 0ull) return true;
		if (rdna4displaytxn::covers(rdna4peer::kLeaseLocalDisplay, 0ull)) return true;
		for (uint32_t retry = 0u; retry < 80u; ++retry) {
			uint64_t tok = 0ull;
			if (rdna4displaytxn::begin(rdna4peer::kLeaseLocalDisplay, 0ull, &tok)) {
				token = tok;
				return true;
			}
			IOSleep(1);
		}
		return false;
	}

	void release() {
		if (token != 0ull) {
			rdna4displaytxn::end(token);
			token = 0ull;
		}
	}

	~SecDpLeaseHolder() { release(); }
	SecDpLeaseHolder() = default;
	SecDpLeaseHolder(const SecDpLeaseHolder &) = delete;
	SecDpLeaseHolder &operator=(const SecDpLeaseHolder &) = delete;
};

struct SecDpHwCookie {
	GarnetDriver *drv { nullptr };
	rdna4aux::ActiveOutput out {};
	SecDpLeaseHolder *lease { nullptr };
	uint32_t maxDispClkKhz { 0u };
	uint32_t maxDppClkKhz { 0u };
};

bool sec_dp_reg_needs_rmw_lease(uint32_t segIdx, uint32_t off) {
	return segIdx == 1u ||
	       (segIdx == 2u && (off == rdna4hdmiauto::kSeg2DccgGateDisable3 ||
	                         off == rdna4modeset::kSeg2DcIpReqCntl));
}

uint32_t sec_dp_rd_seg(void *cookie, uint32_t segIdx, uint32_t off) {
	if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, off)) return 0xFFFFFFFFu;
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (c && c->lease && sec_dp_reg_needs_rmw_lease(segIdx, off)) {
		if (!c->lease->ensure()) return 0xFFFFFFFFu;
	}
	return readSeg(segIdx, off);
}

bool sec_dp_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, off)) return false;
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (c && c->lease && !c->lease->ensure()) return false;
	return writeSegAllowlisted(segIdx, off, val, "sec-dp");
}

uint32_t sec_dp_rd_seg2(void *cookie, uint32_t seg2Off) {
	return sec_dp_rd_seg(cookie, 2u, seg2Off);
}

bool sec_dp_wr_seg2(void *cookie, uint32_t seg2Off, uint32_t val) {
	return sec_dp_wr_seg(cookie, 2u, seg2Off, val);
}

uint64_t sec_dp_now_us(void *) {
	return now_ns() / 1000ULL;
}

void sec_dp_delay_us(void *cookie, uint32_t us) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (us >= 1000u) {
		// Release exclusive display lease across >=1 ms waits so IH VBL/HPD ACKs
		// and primary scanout flips are never stalled by link training or polls.
		if (c && c->lease) c->lease->release();
		IOSleep(us / 1000u);
		const uint32_t rem = us % 1000u;
		if (rem > 0u) dcn_udelay(nullptr, rem);
		return;
	}
	if (us > 0u) dcn_udelay(nullptr, us);
}

bool sec_dp_raise_clocks(void *cookie, uint32_t dispClkKhz, uint32_t dppClkKhz) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	// Always drop display lease before taking SmuSeq inside smu_dal_set_display_clocks.
	if (c && c->lease) c->lease->release();
	auto *dev = (c && c->drv) ? c->drv->deviceContext() : nullptr;
	if (!dev || !dev->rmmio || !dev->smuOnline) return true;

	const uint32_t pllReq = amdgpu::RREG32(*dev, rdna4dal::kRegPllReq);
	const uint32_t dfs0 = amdgpu::RREG32(*dev, rdna4dal::kRegDfs0);
	const uint32_t dfs1 = amdgpu::RREG32(*dev, rdna4dal::kRegDfs1);
	const uint32_t dent = readSeg(1u, rdna4dal::kDmuDentistOff);
	const rdna4dal::Decoded live = rdna4dal::decode_clocks(pllReq, dfs0, dfs1, dent);
	if (live.ok && live.dispKhz >= dispClkKhz && live.dppKhz >= dppClkKhz) {
		return true;
	}

	// Never lower global DISPCLK/DPPCLK below the primary display's live clock floor.
	const uint32_t reqDisp = (live.ok && live.dispKhz > dispClkKhz) ? live.dispKhz : dispClkKhz;
	const uint32_t reqDpp  = (live.ok && live.dppKhz > dppClkKhz) ? live.dppKhz : dppClkKhz;
	if (c->maxDispClkKhz > 0u && reqDisp > c->maxDispClkKhz) return false;
	if (c->maxDppClkKhz > 0u && reqDpp > c->maxDppClkKhz) return false;
	return amdgpu::smu_dal_set_display_clocks(*dev, reqDisp, reqDpp,
	                                          c->maxDispClkKhz, c->maxDppClkKhz) == kIOReturnSuccess;
}

bool sec_dp_phy_control(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
                        uint8_t swing, uint8_t preEmph) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (!c || !c->out.found) return false;
	if (c->lease && !c->lease->ensure()) return false;
	rdna4dpms::DmubCmd cmd {};
	if (!rdna4dpms::build_phy_control_cmd(&cmd, c->out, action, rateCode, lanes, swing, preEmph, 0u)) {
		return false;
	}
	return dmubSubmitRaw(c->drv, cmd.dw);
}

bool sec_dp_dmub_submit(void *cookie, const uint32_t cmdDwords[16]) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (c && c->lease && !c->lease->ensure()) return false;
	return dmubSubmitRaw(c ? c->drv : nullptr, cmdDwords);
}

void sec_dp_sleep_ms(void *cookie, uint32_t ms) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (ms > 0u) {
		if (c && c->lease) c->lease->release();
		IOSleep(ms);
	}
}

rdna4aux::Io make_sec_aux_io(SecDpHwCookie *cookie) {
	return rdna4aux::Io { cookie, sec_dp_rd_seg2, sec_dp_wr_seg2, sec_dp_now_us, sec_dp_delay_us };
}

rdna4ddcpad::DdcPadHw make_sec_pad_hw(SecDpHwCookie *cookie) {
	return rdna4ddcpad::DdcPadHw { cookie, sec_dp_rd_seg2, sec_dp_wr_seg2, sec_dp_sleep_ms };
}

rdna4modeset::Hw make_sec_dp_hw(SecDpHwCookie *cookie) {
	rdna4modeset::Hw hw {};
	hw.cookie = cookie;
	hw.rdSeg = sec_dp_rd_seg;
	hw.wrSeg = sec_dp_wr_seg;
	hw.raiseClocks = sec_dp_raise_clocks;
	hw.phyControl = sec_dp_phy_control;
	hw.nowUs = sec_dp_now_us;
	hw.delayUs = sec_dp_delay_us;
	hw.auxIo = make_sec_aux_io(cookie);
	hw.dmubSubmit = sec_dp_dmub_submit;
	return hw;
}

uint32_t resolve_live_dpref_clk_hz(GarnetDriver *owner,
                                   uint32_t primaryOtg,
                                   uint32_t *maxDispKhzOut,
                                   uint32_t *maxDppKhzOut) {
	if (maxDispKhzOut) *maxDispKhzOut = 0u;
	if (maxDppKhzOut) *maxDppKhzOut = 0u;

	rdna4dal::ClockSnapshot snap {};
	bool haveSnap = dcn_dal_clock_snapshot(&snap);
	if (!haveSnap && owner) {
		haveSnap = dcn_dal_refresh_clock_snapshot(owner, &snap);
	}
	uint32_t pllReq = haveSnap ? snap.references.pllRequest : 0u;
	uint32_t dpRefDfs = haveSnap ? snap.references.dpRefDfs : 0u;
	if (haveSnap) {
		if (maxDispKhzOut && snap.dispclk.count > 0u && snap.dispclk.count <= rdna4dal::kDpmMaxLevels) {
			*maxDispKhzOut = snap.dispclk.kHz[snap.dispclk.count - 1u];
		}
		if (maxDppKhzOut && snap.dppclk.count > 0u && snap.dppclk.count <= rdna4dal::kDpmMaxLevels) {
			*maxDppKhzOut = snap.dppclk.kHz[snap.dppclk.count - 1u];
		}
	}

	auto *dev = owner ? owner->deviceContext() : nullptr;
	if ((pllReq == 0u || pllReq == 0xFFFFFFFFu || dpRefDfs == 0u || dpRefDfs == 0xFFFFFFFFu) &&
	    dev && dev->rmmio) {
		pllReq = amdgpu::RREG32(*dev, rdna4dal::kRegPllReq);
		dpRefDfs = amdgpu::RREG32(*dev, rdna4dal::kRegDpRefDfs);
	}
	const uint32_t priDtoMod = (primaryOtg < DCN41_NUM_PIPES)
	    ? readSeg(1u, rdna4modeset::kSeg1DpDto0Modulo + primaryOtg * 4u)
	    : 0u;
	return rdna4hdmiauto::resolve_dpref_clk_hz(pllReq, dpRefDfs, priDtoMod);
}

void rollback_secondary_det_hw(GarnetDriver *owner, uint32_t secPipe) {
	if (!owner || secPipe >= rdna4det::kNumPipes ||
	    garnet_primary_fb_transitions_blocked() || bind(owner) != 0u) {
		return;
	}
	SecDpLeaseHolder lease;
	if (!lease.ensure()) {
		RDNA4LOG("dual-display: DET%u rollback skipped (lease busy)", secPipe);
		return;
	}
	SecDpHwCookie ck { owner, {}, &lease, 0u, 0u };
	rdna4det::Hw hw {};
	hw.cookie = &ck;
	hw.rdSeg2 = sec_dp_rd_seg2;
	hw.wrSeg2 = sec_dp_wr_seg2;
	hw.delayUs = sec_dp_delay_us;
	const rdna4det::Status st = rdna4det::zero_inactive_pipe_det(hw, secPipe);
	lease.release();
	if (st != rdna4det::kOk) {
		RDNA4LOG("dual-display: DET%u rollback failed (status=%u)", secPipe, static_cast<unsigned>(st));
	}
}

bool disable_secondary_link_hw(GarnetDriver *owner,
                               const rdna4hdmiauto::SecondaryRoute &route,
                               uint32_t secOtg,
                               uint32_t secDig,
                               uint32_t primaryOtg,
                               uint8_t dpRateCode,
                               uint8_t dpLanes) {
	if (!owner || secOtg >= DCN41_NUM_PIPES || secOtg == primaryOtg ||
	    garnet_primary_fb_transitions_blocked() || bind(owner) != 0u) {
		return false;
	}
	rdna4hdmiauto::SecondaryRoute resolved = route;
	resolved.otg = static_cast<uint8_t>(secOtg);
	if (secDig < 4u) resolved.dig = static_cast<uint8_t>(secDig);
	SecDpLeaseHolder lease;
	SecDpHwCookie ck {
		owner,
		rdna4hdmiauto::active_output_for_route(resolved, !resolved.isDp),
		&lease,
		0u,
		0u,
	};
	const rdna4modeset::Hw hw = make_sec_dp_hw(&ck);
	const bool ok = rdna4hdmiauto::disable_secondary_link_hw(
	    hw, resolved, primaryOtg, dpRateCode ? dpRateCode : 0x06u, dpLanes ? dpLanes : 4u);
	lease.release();
	return ok;
}

void teardown_secondary_slots(GarnetDriver *owner, uint32_t hpdMask, bool refreshPipes) {
	ActiveSecondarySlot toTear[kMaxSecondarySlots] {};
	uint32_t tearCount = 0u;
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			if (!gActiveSlots[i].active) continue;
			const bool match = (hpdMask == 0xFFFFFFFFu) ||
			                   (gActiveSlots[i].route.hpd < 32u &&
			                    ((hpdMask & (1u << gActiveSlots[i].route.hpd)) != 0u));
			if (match) {
				toTear[tearCount++] = gActiveSlots[i];
				gActiveSlots[i] = ActiveSecondarySlot {};
			}
		}
		// Keep gAutoSm.activeRoute aligned with any remaining live secondary display.
		if (count_active_slots_locked() > 0u) {
			for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
				if (gActiveSlots[i].active) {
					gAutoSm.activeRoute = gActiveSlots[i].route;
					gAutoSm.activeMode = gActiveSlots[i].mode;
					break;
				}
			}
		}
		format_active_summary_locked();
		IOLockUnlock(gAutoLock);
	}
	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	bool anyNubWithdrawn = false;
	for (uint32_t i = 0u; i < tearCount; ++i) {
		const ActiveSecondarySlot &sl = toTear[i];
		if (sl.otg < DCN41_NUM_PIPES) {
			vblInvalidateOtg(sl.otg);
		}
		if (sl.displayIndex >= 1u && sl.displayIndex <= GARNET_DISP_INDEX_MAX) {
			GarnetDisplayNub::withdraw(sl.displayIndex);
			anyNubWithdrawn = true;
			(void)teardownSecondaryPlane(owner, sl.displayIndex);
		}
		if (sl.otg < DCN41_NUM_PIPES) {
			if (!disable_secondary_link_hw(owner, sl.route, sl.otg, sl.route.dig, primaryOtg,
			                               sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate,
			                               sl.mode.dpLanes)) break;
		}
		const uint32_t rollbackPipe = (sl.hubp < rdna4det::kNumPipes) ? sl.hubp : sl.otg;
		if (rollbackPipe < rdna4det::kNumPipes) {
			rollback_secondary_det_hw(owner, rollbackPipe);
		}
	}
	if (refreshPipes && anyNubWithdrawn) {
		(void)rdna4disp_refresh_pipes();
	}
}

void teardown_active_secondary(GarnetDriver *owner, bool refreshPipes) {
	teardown_secondary_slots(owner, 0xFFFFFFFFu, refreshPipes);
}

__attribute__((noinline))
bool probe_secondary_dp_sink(GarnetDriver *owner,
                             const rdna4hdmiauto::SecondaryRoute &cand,
                             uint8_t edid[256],
                             uint32_t *edidLenOut,
                             rdna4aux::DpcdCaps *dpcdOut,
                             rdna4hdmiauto::SecondaryFallbackLadder *ladderOut) {
	*edidLenOut = 0u;
	*dpcdOut = rdna4aux::DpcdCaps {};
	*ladderOut = rdna4hdmiauto::SecondaryFallbackLadder {};

	SecDpHwCookie ck { owner, rdna4hdmiauto::active_output_for_route(cand, false), nullptr, 0u, 0u };
	const rdna4aux::Io auxIo = make_sec_aux_io(&ck);
	const rdna4ddcpad::DdcPadHw padHw = make_sec_pad_hw(&ck);

	// 1. Short exclusive lease ONLY for shared GPIO AUX pad routing restoration.
	{
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			ladderOut->failReason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		(void)rdna4hpd::restore_aux_routing(padHw, auxIo, cand.auxLine, cand.hpd);
	}

	// 2. Shared fast lease for secondary AUX EDID + DPCD transactions so primary scanout
	//    and IH VBL/HPD ACKs continue concurrently without exclusive lease stalls.
	{
		rdna4_display_fast_txn fastTxn(false);
		if (!fastTxn.ok) {
			ladderOut->failReason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		size_t edidBytesRead = 0u;
		const uint32_t er = rdna4aux::readEdidOverAux(auxIo, cand.auxLine, cand.hpd, edid, 2u, &edidBytesRead);
		if (er != rdna4aux::kOk || edidBytesRead < 128u || !rdna4edidmodes::baseBlockValid(edid)) {
			ladderOut->failReason = rdna4hdmiauto::Reason::BadEdid;
			return false;
		}
		*edidLenOut = (edidBytesRead >= GARNET_DISP_EDID_BYTES && edid[126] != 0u) ? GARNET_DISP_EDID_BYTES : 128u;
		if (*edidLenOut == 128u) bzero(edid + 128u, 128u);

		if (rdna4aux::readDpcdCaps(auxIo, cand.auxLine, cand.hpd, dpcdOut) != rdna4aux::kOk || !dpcdOut->valid) {
			ladderOut->failReason = rdna4hdmiauto::Reason::BadEdid;
			return false;
		}
	}

	*ladderOut = rdna4hdmiauto::build_dp_fallback_ladder(edid, *edidLenOut, *dpcdOut, cand.maxLinkRateMbps);
	return ladderOut->count > 0u && ladderOut->modes[0].ok;
}

__attribute__((noinline))
bool probe_secondary_hdmi_sink(const rdna4hdmiauto::SecondaryRoute &cand,
                               uint8_t edid[256],
                               uint32_t *edidLenOut,
                               rdna4hdmiauto::ScdcProbe *scdcOut,
                               rdna4hdmiauto::SecondaryFallbackLadder *ladderOut) {
	*edidLenOut = 0u;
	*scdcOut = rdna4hdmiauto::ScdcProbe {};
	*ladderOut = rdna4hdmiauto::SecondaryFallbackLadder {};

	uint32_t es = RDNA4DR_BUSY;
	{
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			ladderOut->failReason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		es = dcn_ddc_edid_read(cand.ddcLine, edid);
	}
	if (es != RDNA4DR_OK || !rdna4edidmodes::baseBlockValid(edid)) {
		RDNA4LOG("dual-display: DDC%u EDID read failed (status %u)", cand.ddcLine, es);
		ladderOut->failReason = rdna4hdmiauto::Reason::BadEdid;
		return false;
	}
	uint32_t edidLen = GARNET_DISP_EDID_BYTES;
	if (edid[126] == 0u) {
		bzero(edid + 128u, 128u);
		edidLen = 128u;
	}
	*edidLenOut = edidLen;

	scdcOut->attempted = true;
	uint64_t scdcWords[13] {};
	const uint64_t scdcArg = static_cast<uint64_t>(cand.ddcLine) |
	                         (static_cast<uint64_t>(RDNA4DR_SCDC_SINK_VERSION) << 8) | (1ULL << 16);
	if (scdcRead(scdcArg, scdcWords, 13u) == RDNA4DR_OK) {
		uint8_t scdcBytes[RDNA4DR_SCDC_LEN_MAX] {};
		rdna4dr_scdc_extract(scdcWords, scdcBytes);
		scdcOut->readable = true;
		scdcOut->sinkVersion = scdcBytes[0];
	}

	*ladderOut = rdna4hdmiauto::build_hdmi_fallback_ladder(edid, edidLen, *scdcOut, /*preferAbi2Profile=*/false);
	return ladderOut->count > 0u && ladderOut->modes[0].ok;
}

__attribute__((noinline))
bool publish_secondary_plane_and_nub(GarnetDriver *owner,
                                     const rdna4hdmiauto::SecondaryRoute &route,
                                     const rdna4multi::PipeTuple &secPipe,
                                     uint32_t primaryOtg,
                                     const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                     const uint8_t edid[256],
                                     uint32_t edidLen,
                                     uint32_t displayIndex,
                                     rdna4hdmiauto::Reason *failReasonOut) {
	if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::Ok;

	// 1. Allocate VRAM A/B buffers and bring up the secondary HUBP/DPP/MPC scanout plane.
	SecondaryPlaneInfo plane {};
	const rdna4secplane::Status plSt = bringupSecondaryPlane(
	    owner, displayIndex, secPipe.hubp, secPipe.otg, primaryOtg,
	    mode.timing, secPipe.detSegsPrimary, &plane);
	if (plSt != rdna4secplane::Status::Ok) {
		RDNA4LOG("dual-display: secondary plane bringup failed on pipe=%u otg=%u (%s)",
		         secPipe.hubp, secPipe.otg, rdna4secplane::status_name(plSt));
		if (failReasonOut) *failReasonOut = plSt == rdna4secplane::Status::MmioUnavailable
		    ? rdna4hdmiauto::Reason::MmioUnavailable : rdna4hdmiauto::Reason::PipeBringupFailed;
		return false;
	}

	// 2. Build dynamic ABI 3 GarnetDispSnap and publish GarnetDisplayNub under IOPCIDevice.
	const uint64_t totalPx = static_cast<uint64_t>(plane.hTotal) * static_cast<uint64_t>(plane.vTotal);
	if (totalPx == 0ULL || (edidLen != 128u && edidLen != GARNET_DISP_EDID_BYTES)) {
		(void)teardownSecondaryPlane(owner, displayIndex);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::NubPublishFailed;
		return false;
	}

	GarnetDispSnap snap {};
	snap.index = displayIndex;
	snap.otg = plane.otg;
	snap.ddcLine = route.ddcLine;
	snap.w = plane.width;
	snap.h = plane.height;
	snap.pitchBytes = plane.pitchBytes;
	snap.fmt = GARNET_DISP_FMT_ARGB8888;
	snap.refresh1616 = static_cast<uint32_t>((plane.pixHz << 16) / totalPx);
	snap.pixHz = plane.pixHz;
	snap.aperPhys = plane.aperPhysA;
	snap.aperLen = plane.frameBytes;
	snap.mcA = plane.mcA;
	snap.mcB = plane.mcB;
	snap.edidLen = edidLen;
	memcpy(snap.edid, edid, edidLen);

	if (!GarnetDisplayNub::publishDynamic(owner, snap, plane.hTotal, plane.vTotal, route.isDp)) {
		RDNA4LOG("dual-display: GarnetDisplayNub publish failed for index=%u otg=%u", displayIndex, plane.otg);
		(void)teardownSecondaryPlane(owner, displayIndex);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::NubPublishFailed;
		return false;
	}

	// 3. Wait briefly for GarnetFramebuffer to match our nub, then refresh multi-pipe table.
	for (uint32_t waitedMs = 0u; waitedMs < 1500u; waitedMs += 25u) {
		if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) break;
		if (IOService *fb = GarnetDisplayNub::framebufferOf(displayIndex)) {
			fb->release();
			break;
		}
		IOSleep(25);
	}
	const bool pipesRefreshed = rdna4disp_refresh_pipes();
	RDNA4LOG("dual-display: index=%u otg=%u hubp=%u %s published (%ux%u, pipesRefreshed=%u)",
	         displayIndex, plane.otg, plane.pipe, route.isDp ? "DP" : "HDMI",
	         plane.width, plane.height, pipesRefreshed ? 1u : 0u);
	return true;
}

// Execute bounded secondary bringup (DP or HDMI) routed through AtomBIOS topology,
// dcn_multihead.cpp, link bringup, dcn_secondary_plane.cpp, and GarnetDisplayNub.
__attribute__((noinline))
rdna4hdmiauto::Reason bringup_route(GarnetDriver *owner,
                                    const rdna4hdmiauto::SecondaryRoute &route,
                                    uint32_t displayIndex,
                                    uint32_t targetDisplayId,
                                    uint32_t primaryOtg,
                                    const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                    const rdna4hdmiauto::ScdcProbe &scdc,
                                    const rdna4aux::DpcdCaps &dpcd,
                                    bool allowFrl,
                                    const rdna4multi::MultiHeadPlan &mhPlan,
                                    const uint8_t edid[256],
                                    uint32_t edidLen,
                                    bool *hubpAndNubReadyOut,
                                    uint8_t *trainedRateOut,
                                    rdna4multi::PipeTuple *secPipeOut) {
	if (hubpAndNubReadyOut) *hubpAndNubReadyOut = false;
	if (trainedRateOut) *trainedRateOut = 0u;
	if (secPipeOut) *secPipeOut = rdna4multi::PipeTuple {};
	amdgpu::BringupContext *ctx = owner ? owner->bringupContext() : nullptr;
	if (!ctx) return rdna4hdmiauto::Reason::PrimaryNotReady;

	const rdna4multi::PipeTuple *secPipe = nullptr;
	for (uint32_t i = 0u; i < mhPlan.activeDisplays && i < rdna4multi::kMaxDisplays; ++i) {
		if (mhPlan.heads[i].active && mhPlan.heads[i].displayId == targetDisplayId) {
			secPipe = &mhPlan.heads[i];
			break;
		}
	}
	if (!secPipe) return rdna4hdmiauto::Reason::PipeBringupFailed;
	if (secPipeOut) *secPipeOut = *secPipe;

	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		return rdna4hdmiauto::Reason::Busy;
	}

	uint8_t trainedRate = mode.dpLinkRate;

	// 1. Train/enable the secondary link BEFORE mutating multi-head CRB/DET so a cold-start
	//    link failure never leaves secondary DET dirty or triggers collateral primary fallback.
	if (route.isDp) {
		// 1a. Secondary DisplayPort cold-start bringup on allocated OTG/DIG/PHY.
		rdna4hdmiauto::SecondaryRoute resolved = route;
		resolved.otg = static_cast<uint8_t>(secPipe->otg);
		resolved.dig = static_cast<uint8_t>(secPipe->dig);

		uint32_t maxDispKhz = 0u;
		uint32_t maxDppKhz = 0u;
		const uint32_t dprefClkHz =
		    resolve_live_dpref_clk_hz(owner, primaryOtg, &maxDispKhz, &maxDppKhz);

		SecDpLeaseHolder lease;
		SecDpHwCookie ck {
			owner,
			rdna4hdmiauto::active_output_for_route(resolved, false),
			&lease,
			maxDispKhz,
			maxDppKhz,
		};
		const rdna4modeset::Hw dpHw = make_sec_dp_hw(&ck);
		rdna4hdmiauto::SecondaryDpBringupDiag diag {};
		const bool dpOk = rdna4hdmiauto::bringup_secondary_dp_link(
		    dpHw, resolved, dpcd, mode, dprefClkHz, &trainedRate, &diag);
		lease.release();
		if (!dpOk) {
			if (diag.fault.lost) {
				RDNA4LOG("dual-display: DP OTG%u DIG%u stopped at %s, unreadable seg%u+%#x",
				         resolved.otg, resolved.dig, rdna4hdmiauto::sec_dp_fail_stage_name(diag.stage),
				         diag.fault.segment, diag.fault.offset);
				return rdna4hdmiauto::Reason::MmioUnavailable;
			}
			RDNA4LOG("dual-display: DP secondary link bringup failed stage=%s OTG%u DIG%u AUX%u dpref=%uHz "
			         "pg=%#x dtb=%#x optcClk=%#x otgClk=%#x otgCtrl=%#x beCntl=%#x fifo=%#x vid=%#x dpcd=%u(%#02x/%#02x/%#02x)",
			         rdna4hdmiauto::sec_dp_fail_stage_name(diag.stage),
			         resolved.otg, resolved.dig, resolved.auxLine, diag.dprefClkHz,
			         diag.domainPgStatus, diag.dtbclkPCntl, diag.optcInClkCtrl,
			         diag.otgClkCtrl, diag.otgControl, diag.digBeCntl,
			         diag.digFifoCtrl0, diag.dpVidStreamCntl,
			         diag.dpcdStatusValid ? 1u : 0u,
			         diag.dpcdLane01Status, diag.dpcdLane23Status, diag.dpcdLaneAlignStatus);
			return rdna4hdmiauto::Reason::PipeBringupFailed;
		}
		if (trainedRateOut) *trainedRateOut = trainedRate;
		RDNA4LOG("dual-display: DP secondary link trained rate=%#x lanes=%u on OTG%u DIG%u AUX%u (%ux%u@%ukHz, dpref=%uHz)",
		         trainedRate, mode.dpLanes, resolved.otg, resolved.dig, resolved.auxLine,
		         mode.timing.width, mode.timing.height, mode.pixelClockKhz, dprefClkHz);
	} else {
		// 1b. Secondary HDMI bringup enforcing single-FRL-encoder silicon limit.
		const rdna4hdmi::HdmiModePlan hdmiPlan = rdna4hdmi::plan_hdmi_mode(
		    mode.timing, mode.caps, scdc, mode.bpc, /*hdr10=*/false, allowFrl, /*dscBppX16=*/0u);
		if (hdmiPlan.status != rdna4hdmi::HdmiPlanStatus::Ok) {
			RDNA4LOG("dual-display: plan_hdmi_mode rejected %ux%u@%ukHz (status=%u allowFrl=%u)",
			         mode.timing.width, mode.timing.height, mode.pixelClockKhz,
			         static_cast<unsigned>(hdmiPlan.status), allowFrl ? 1u : 0u);
			return (hdmiPlan.status == rdna4hdmi::HdmiPlanStatus::FrlDisabled ||
			        hdmiPlan.status == rdna4hdmi::HdmiPlanStatus::FrlNotSupportedBySink)
			           ? rdna4hdmiauto::Reason::FrlUnsupported
			           : rdna4hdmiauto::Reason::NoSafeMode;
		}

		rdna4hdmi::HdmiRoute hRoute {};
		hRoute.otg = secPipe->otg;
		hRoute.dig = secPipe->dig;
		hRoute.link = route.link;
		hRoute.hpd = route.hpd;
		hRoute.ddcLine = route.ddcLine;
		hRoute.pllIdx = route.pll;

		// Cold-start secondary HDMI: prior link was never active, so prior.pixelClockKhz=0
		// ensures rollback disables clocks/PHY instead of re-enabling an inactive link.
		rdna4hdmi::HdmiPriorLink prior {};
		prior.transport = rdna4hdmi::HdmiTransport::None;
		prior.pixelClockKhz = 0u;
		prior.bpc = 8u;
		prior.scdcPresent = mode.caps.scdcPresent && scdc.readable;

		rdna4hdmi::AviInfoParams avi {};
		avi.encoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
		avi.colorimetry = rdna4hdmi::HdmiColorimetry::Bt709;
		avi.quantRange = rdna4hdmi::HdmiQuantRange::Full;

		const rdna4hdmi::HdmiSwitchResult sw =
		    switchHdmiRefreshRate(owner, hRoute, mode.timing, hdmiPlan, prior, avi, nullptr, /*coldStart=*/true);
		if (sw.status != rdna4hdmi::HdmiSwitchStatus::Ok) {
			if (sw.fault.lost) return rdna4hdmiauto::Reason::MmioUnavailable;
			return (sw.status == rdna4hdmi::HdmiSwitchStatus::ClockDmubFailed)
			           ? rdna4hdmiauto::Reason::DmubFailed
			           : rdna4hdmiauto::Reason::PipeBringupFailed;
		}
		RDNA4LOG("dual-display: HDMI secondary link trained on OTG%u DIG%u DDC%u (%ux%u@%ukHz, %ubpc SDR)",
		         secPipe->otg, secPipe->dig, route.ddcLine,
		         mode.timing.width, mode.timing.height, mode.pixelClockKhz,
		         static_cast<unsigned>(mode.bpc ? mode.bpc : 8u));
	}

	// 2. Program multi-head CRB/DET budget only once the secondary link is live.
	//    The newly brought-up secondary HUBP is not unblanked until Step 3, so defer
	//    DET_SIZE_CURRENT verification for that pipe until bringup_secondary_plane Step 6c.
	const uint32_t deferredCurMask =
	    (secPipe->hubp < rdna4det::kNumPipes) ? (1u << secPipe->hubp) : 0u;
	const rdna4det::Status crbSt = applyMultiHeadCrbPlan(owner, mhPlan, deferredCurMask);
	if (crbSt != rdna4det::kOk) {
		RDNA4LOG("dual-display: applyMultiHeadCrbPlan failed (status=%u); rolling back secondary link",
		         static_cast<unsigned>(crbSt));
		if (!disable_secondary_link_hw(owner, route, secPipe->otg, secPipe->dig, primaryOtg,
		                               trainedRate, mode.dpLanes)) return rdna4hdmiauto::Reason::MmioUnavailable;
		rollback_secondary_det_hw(owner, secPipe->hubp);
		return rdna4hdmiauto::Reason::CrbBudgetInsufficient;
	}

	// 3. Bring up secondary scanout plane and publish GarnetDisplayNub on distinct displayIndex.
	rdna4hdmiauto::Reason pubFail = rdna4hdmiauto::Reason::Ok;
	const bool ready = publish_secondary_plane_and_nub(
	    owner, route, *secPipe, primaryOtg, mode, edid, edidLen, displayIndex, &pubFail);
	if (!ready && pubFail != rdna4hdmiauto::Reason::MmioUnavailable) {
		if (!disable_secondary_link_hw(owner, route, secPipe->otg, secPipe->dig, primaryOtg,
		                               trainedRate, mode.dpLanes)) return rdna4hdmiauto::Reason::MmioUnavailable;
		rollback_secondary_det_hw(owner, secPipe->hubp);
	}
	if (hubpAndNubReadyOut) *hubpAndNubReadyOut = ready;
	return ready ? rdna4hdmiauto::Reason::Ok : pubFail;
}

struct PrimaryPlanContext {
	uint32_t primaryOtg { 0u };
	uint32_t priDetPipe { 0u };
	uint32_t priDig { 0xFFu };
	uint32_t priHpd { 0xFFu };
	rdna4hdmiauto::PrimaryPipeTopology priTopo {};
	rdna4hdmiauto::PrimaryLiveTiming priLive {};
	bool priDscActive { false };
	uint8_t priDscSlicesH { 0u };
	uint16_t priDscBppX16 { 0u };
	bool primaryIsHdmiFrl { false };
};

__attribute__((noinline))
uint32_t build_routes_from_vfct(GarnetDriver *owner,
                                uint32_t primaryOtg,
                                uint32_t priDig,
                                uint32_t priLink,
                                uint32_t priHpd,
                                rdna4hdmiauto::SecondaryRoute routes[rdna4det::kNumPipes]) {
	rdna4atom::DisplayTopology atomTopo {};
	const uint8_t *romBytes = nullptr;
	uint32_t romSize = 0u;
	if (owner && owner->validatedVfctRom(&romBytes, &romSize) && romBytes && romSize > 0u) {
		if (rdna4atom::parse_display_topology(romBytes, romSize, atomTopo)) {
			RDNA4LOG("dual-display: AtomBIOS topology %u connectors (%u DP, %u HDMI, gpio_lut=%u)",
			         atomTopo.count, atomTopo.dpCount, atomTopo.hdmiCount, atomTopo.hasGpioLut ? 1u : 0u);
			for (uint32_t ci = 0u; ci < atomTopo.count && ci < rdna4atom::kMaxConnectors; ++ci) {
				const auto &c = atomTopo.connectors[ci];
				if (c.kind != rdna4atom::ConnectorKind::DisplayPort &&
				    c.kind != rdna4atom::ConnectorKind::UsbC &&
				    c.kind != rdna4atom::ConnectorKind::Edp &&
				    c.kind != rdna4atom::ConnectorKind::Hdmi &&
				    c.kind != rdna4atom::ConnectorKind::Dvi) {
					continue;
				}
				if (c.dig >= 4u || c.phy >= 4u || c.hpdIndex >= rdna4hpd::kMaxHpdPins || c.ddcLine >= 6u) {
					RDNA4LOG("dual-display: AtomBIOS connector[%u] exceeds DCN41 HW bounds "
					         "(dig=%u phy=%u hpd=%u ddc=%u); skipped",
					         ci, c.dig, c.phy, c.hpdIndex, c.ddcLine);
				}
			}
		}
	}
	return rdna4hdmiauto::build_secondary_routes_from_topology(
	    atomTopo.valid ? &atomTopo : nullptr, primaryOtg, priDig, priLink, priHpd, routes);
}

__attribute__((noinline))
bool plan_and_try_rung(GarnetDriver *owner,
                       const PrimaryPlanContext &pctx,
                       const ActiveSecondarySlot *activeSnap,
                       uint32_t activeSnapCount,
                       const rdna4hdmiauto::SecondaryRoute &cand,
                       uint32_t dispIdx,
                       uint32_t secPrefOtg,
                       const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                       const rdna4hdmiauto::ScdcProbe &scdc,
                       const rdna4aux::DpcdCaps &dpcd,
                       uint32_t priCur,
                       uint32_t partnerCur,
                       uint32_t compEff,
                       bool probeStarted,
                       uint32_t probeGen,
                       uint32_t rung,
                       uint32_t ladderCount,
                       const uint8_t edid[256],
                       uint32_t edidLen,
                       rdna4atom::FrlEncoderBudget &frlBudget,
                       ActiveSecondarySlot *slotOut,
                       rdna4hdmiauto::Reason *failReasonOut) {
	if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::PipeBringupFailed;
	rdna4multi::DisplayRequest reqs[rdna4multi::kMaxDisplays] {};
	uint32_t nReqs = 0u;
	reqs[nReqs].active = true;
	reqs[nReqs].displayId = 1u;
	reqs[nReqs].dig = (pctx.priDig < 4u) ? pctx.priDig : rdna4multi::kPipeNone;
	reqs[nReqs].hpd = (pctx.priHpd < 4u) ? pctx.priHpd : 0u;
	reqs[nReqs].preferredOtg = pctx.priDetPipe;
	reqs[nReqs].preferredPartnerPipe = pctx.priTopo.odmActive ? pctx.priTopo.partnerPipe : rdna4multi::kPipeNone;
	reqs[nReqs].pinnedPrimary = true;
	reqs[nReqs].isDp = pctx.priLive.isDp;
	reqs[nReqs].width = pctx.priLive.width;
	reqs[nReqs].height = pctx.priLive.height;
	reqs[nReqs].hTotal = pctx.priLive.hTotal;
	reqs[nReqs].vTotal = pctx.priLive.vTotal;
	reqs[nReqs].pixelClockKhz = pctx.priLive.pixelClockKhz;
	reqs[nReqs].bpc = pctx.priLive.bpc;
	reqs[nReqs].forceOdm2to1 = pctx.priTopo.odmActive;
	if (pctx.priDscActive && pctx.priDscSlicesH > 0u) {
		rdna4multi::DisplayRequest probeDsc = reqs[nReqs];
		probeDsc.dscEnabled = true;
		probeDsc.dscSlicesH = pctx.priDscSlicesH;
		probeDsc.dscBppX16 = pctx.priDscBppX16;
		if (rdna4multi::validate_dsc_odm_alignment(probeDsc, pctx.priTopo.odmActive, nullptr)) {
			reqs[nReqs].dscEnabled = true;
			reqs[nReqs].dscSlicesH = pctx.priDscSlicesH;
			reqs[nReqs].dscBppX16 = pctx.priDscBppX16;
		}
	}
	reqs[nReqs].hasDmlDet = true;
	reqs[nReqs].dmlDetSegs[0] = priCur;
	reqs[nReqs].dmlDetSegs[1] = pctx.priTopo.odmActive ? partnerCur : 0u;
	++nReqs;

	for (uint32_t ai = 0u; ai < activeSnapCount && nReqs + 1u < rdna4multi::kMaxDisplays; ++ai) {
		const ActiveSecondarySlot &sl = activeSnap[ai];
		reqs[nReqs].active = true;
		reqs[nReqs].displayId = 1u + sl.displayIndex;
		reqs[nReqs].dig = sl.route.dig;
		reqs[nReqs].hpd = sl.route.hpd;
		reqs[nReqs].preferredOtg = sl.otg;
		reqs[nReqs].pinnedPrimary = false;
		reqs[nReqs].isDp = sl.route.isDp;
		reqs[nReqs].width = sl.mode.timing.width;
		reqs[nReqs].height = sl.mode.timing.height;
		reqs[nReqs].hTotal = sl.mode.timing.width + sl.mode.timing.hBlank;
		reqs[nReqs].vTotal = sl.mode.timing.height + sl.mode.timing.vBlank;
		reqs[nReqs].pixelClockKhz = sl.mode.pixelClockKhz;
		reqs[nReqs].bpc = sl.mode.bpc ? sl.mode.bpc : 8u;
		reqs[nReqs].hasDmlDet = true;
		reqs[nReqs].dmlDetSegs[0] = rdna4hdmiauto::kMinSecondaryDetSegs;
		++nReqs;
	}

	const uint32_t targetDisplayId = 1u + dispIdx;
	reqs[nReqs].active = true;
	reqs[nReqs].displayId = targetDisplayId;
	reqs[nReqs].dig = cand.dig;
	reqs[nReqs].hpd = cand.hpd;
	reqs[nReqs].preferredOtg = secPrefOtg;
	reqs[nReqs].pinnedPrimary = false;
	reqs[nReqs].isDp = cand.isDp;
	reqs[nReqs].width = mode.timing.width;
	reqs[nReqs].height = mode.timing.height;
	reqs[nReqs].hTotal = mode.timing.width + mode.timing.hBlank;
	reqs[nReqs].vTotal = mode.timing.height + mode.timing.vBlank;
	reqs[nReqs].pixelClockKhz = mode.pixelClockKhz;
	reqs[nReqs].bpc = mode.bpc ? mode.bpc : 8u;
	reqs[nReqs].hasDmlDet = true;
	reqs[nReqs].dmlDetSegs[0] = rdna4hdmiauto::kMinSecondaryDetSegs;
	++nReqs;

	const rdna4multi::MultiHeadPlan mhPlan =
	    planMultiHeadTopology(owner, reqs, nReqs, /*maxDispClkKhz=*/0u, /*maxDppClkKhz=*/0u, compEff);
	if (mhPlan.status != rdna4multi::AllocStatus::Ok) {
		RDNA4LOG("dual-display: planMultiHeadTopology rejected %s%u rung %u/%u %ux%u@%ukHz (%s)",
		         cand.isDp ? "AUX" : "DDC",
		         cand.isDp ? cand.auxLine : cand.ddcLine,
		         rung + 1u, ladderCount,
		         mode.timing.width, mode.timing.height, mode.pixelClockKhz,
		         rdna4multi::alloc_status_name(mhPlan.status));
		if (failReasonOut) {
			*failReasonOut = (mhPlan.status == rdna4multi::AllocStatus::CrbBudgetExceeded)
			                     ? rdna4hdmiauto::Reason::CrbBudgetInsufficient
			                     : rdna4hdmiauto::Reason::PipeBringupFailed;
		}
		return false;
	}

	const bool allowFrl = !cand.isDp && rdna4hdmiauto::allow_secondary_hdmi_frl(
	    frlBudget, pctx.primaryIsHdmiFrl, static_cast<uint8_t>(pctx.priDig), cand.dig,
	    hdmiFrlLatchedOn() && hdmiFrlPhyReady());

	bool probeStillValid = true;
	IOLockLock(gAutoLock);
	probeStillValid = (!probeStarted || gAutoSm.can_commit_probe(probeGen)) && !gAutoTeardownPending;
	IOLockUnlock(gAutoLock);
	if (!probeStillValid) {
		if (allowFrl) frlBudget.release(cand.dig);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::Unplugged;
		return false;
	}

	bool routeNubOk = false;
	uint8_t trainedRate = 0u;
	rdna4multi::PipeTuple secPipe {};
	const rdna4hdmiauto::Reason br = bringup_route(
	    owner, cand, dispIdx, targetDisplayId, pctx.primaryOtg, mode, scdc, dpcd,
	    allowFrl, mhPlan, edid, edidLen, &routeNubOk, &trainedRate, &secPipe);
	if (br == rdna4hdmiauto::Reason::Ok && routeNubOk) {
		if (slotOut) {
			ActiveSecondarySlot slot {};
			slot.active = true;
			slot.displayIndex = dispIdx;
			slot.otg = secPipe.otg;
			slot.hubp = secPipe.hubp;
			slot.route = cand;
			slot.route.displayIndex = static_cast<uint8_t>(dispIdx);
			slot.route.otg = static_cast<uint8_t>(secPipe.otg);
			slot.route.dig = static_cast<uint8_t>(secPipe.dig);
			slot.mode = mode;
			slot.trainedRate = trainedRate;
			slot.agdcState = rdna4hdmiauto::build_secondary_agdc_port_state(
			    slot.route, mode, edid, edidLen,
			    cand.isDp ? &dpcd : nullptr, trainedRate, DCN41_NUM_PIPES);
			*slotOut = slot;
		}
		return true;
	}
	if (allowFrl) frlBudget.release(cand.dig);
	if (failReasonOut) {
		*failReasonOut = (br != rdna4hdmiauto::Reason::Ok) ? br : rdna4hdmiauto::Reason::NubPublishFailed;
	}
	return false;
}

__attribute__((noinline))
bool probe_and_bringup_candidate(GarnetDriver *owner,
                                 const PrimaryPlanContext &pctx,
                                 const ActiveSecondarySlot *activeSnap,
                                 uint32_t activeSnapCount,
                                 const rdna4hdmiauto::SecondaryRoute &cand,
                                 uint32_t dispIdx,
                                 uint32_t secPrefOtg,
                                 bool probeStarted,
                                 uint32_t probeGen,
                                 uint32_t *preparedSecDetSegs,
                                 rdna4atom::FrlEncoderBudget &frlBudget,
                                 ActiveSecondarySlot *slotOut,
                                 rdna4hdmiauto::Reason *failReasonOut,
                                 bool *abortLoopOut) {
	if (abortLoopOut) *abortLoopOut = false;
	rdna4hdmiauto::SecondaryRoute activeCand = cand;
	uint8_t edid[256] {};
	uint32_t edidLen = 0u;
	rdna4hdmiauto::ScdcProbe scdc {};
	rdna4aux::DpcdCaps dpcd {};
	rdna4hdmiauto::SecondaryFallbackLadder ladder {};
	bool probed = activeCand.isDp
	    ? probe_secondary_dp_sink(owner, activeCand, edid, &edidLen, &dpcd, &ladder)
	    : probe_secondary_hdmi_sink(activeCand, edid, &edidLen, &scdc, &ladder);
	if (!probed && activeCand.isDp &&
	    ladder.failReason == rdna4hdmiauto::Reason::BadEdid &&
	    activeCand.ddcLine < rdna4ddcpad::kMaxDdcLines) {
		// Passive DP++ (dual-mode) I2C DDC fallback on the shared connector pad.
		const rdna4hdmiauto::SecondaryRoute hdmiCand =
		    rdna4hdmiauto::route_as_passive_dp_plus_hdmi(activeCand);
		SecDpHwCookie padCk { owner, rdna4hdmiauto::active_output_for_route(hdmiCand, true), nullptr, 0u, 0u };
		const rdna4ddcpad::DdcPadHw padHw = make_sec_pad_hw(&padCk);
		bool padSwitched = false;
		{
			rdna4_display_txn padTxn(rdna4peer::kLeaseLocalDisplay);
			if (padTxn.ok) {
				padSwitched = rdna4ddcpad::set_ddc_pad_mode(padHw, hdmiCand.ddcLine, /*i2cMode=*/true);
			}
		}
		if (padSwitched) {
			if (probe_secondary_hdmi_sink(hdmiCand, edid, &edidLen, &scdc, &ladder) && ladder.count > 0u) {
				activeCand = hdmiCand;
				probed = true;
				RDNA4LOG("dual-display: passive DP++ I2C EDID fallback succeeded on DDC%u (%u B)",
				         activeCand.ddcLine, edidLen);
			} else {
				rdna4_display_txn padTxn(rdna4peer::kLeaseLocalDisplay);
				if (padTxn.ok) {
					(void)rdna4ddcpad::set_ddc_pad_mode(padHw, hdmiCand.ddcLine, /*i2cMode=*/false);
				}
			}
		}
	}
	if (!probed || ladder.count == 0u) {
		RDNA4LOG("dual-display: %s%u no safe mode (%s)",
		         activeCand.isDp ? "AUX" : "DDC",
		         activeCand.isDp ? activeCand.auxLine : activeCand.ddcLine,
		         rdna4hdmiauto::reason_name(ladder.failReason));
		if (failReasonOut) *failReasonOut = ladder.failReason;
		return false;
	}

	const uint32_t neededSecDet = (activeSnapCount + 1u) * rdna4hdmiauto::kMinSecondaryDetSegs;
	if (neededSecDet > *preparedSecDetSegs) {
		if (!garnet_primary_fb_prepare_for_secondary(owner, neededSecDet)) {
			RDNA4LOG("dual-display: primary FB prepare for %u secondary head(s) (%u DET segs) failed",
			         activeSnapCount + 1u, neededSecDet);
			if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::CrbBudgetInsufficient;
			if (abortLoopOut) *abortLoopOut = true;
			return false;
		}
		*preparedSecDetSegs = neededSecDet;
	}

	const uint32_t priDetRaw = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4det::kSeg2Det0Ctrl + pctx.priDetPipe);
	const uint32_t partnerDetRaw = pctx.priTopo.odmActive
	    ? dcn_rreg(&gDcn, gDcn.seg[2] + rdna4det::kSeg2Det0Ctrl + pctx.priTopo.partnerPipe)
	    : 0u;
	const uint32_t compRaw = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4det::kSeg2CompbufCtrl);
	uint32_t priCur = 0u;
	uint32_t partnerCur = 0u;
	if (!rdna4hdmiauto::primary_det_compatible_for_secondary(priDetRaw,
	                                                         pctx.priTopo.odmActive,
	                                                         partnerDetRaw,
	                                                         compRaw,
	                                                         neededSecDet,
	                                                         rdna4hdmiauto::kMinPrimaryDetSegs,
	                                                         &priCur,
	                                                         &partnerCur)) {
		RDNA4LOG("dual-display: CRB/DET budget incompatible (priDet=%#010x partnerDet=%#010x odm=%u compbuf=%#010x need=%u)",
		         priDetRaw, partnerDetRaw, pctx.priTopo.odmActive ? 1u : 0u, compRaw, neededSecDet);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::CrbBudgetInsufficient;
		return false;
	}
	const uint32_t compEff = ((compRaw & rdna4det::kDetSizeMask) > ((compRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift))
	                             ? (compRaw & rdna4det::kDetSizeMask)
	                             : ((compRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift);

	const uint64_t fallbackStartMs = now_ns() / 1000000ULL;
	for (uint32_t rung = 0u; rung < ladder.count; ++rung) {
		const uint64_t nowMs = now_ns() / 1000000ULL;
		const uint64_t elapsedMs = (nowMs >= fallbackStartMs) ? (nowMs - fallbackStartMs) : 0ULL;
		const bool stopping = (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) ||
		                      garnet_primary_fb_transitions_blocked();
		const bool liveHpdHigh = rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(activeCand.hpd));
		if (stopping || !liveHpdHigh || elapsedMs >= rdna4hdmiauto::kSecondaryFallbackBudgetMs) {
			if (failReasonOut) {
				*failReasonOut = !liveHpdHigh ? rdna4hdmiauto::Reason::Unplugged : rdna4hdmiauto::Reason::Busy;
			}
			return false;
		}

		rdna4hdmiauto::Reason rungFail = rdna4hdmiauto::Reason::PipeBringupFailed;
		if (plan_and_try_rung(owner, pctx, activeSnap, activeSnapCount, activeCand, dispIdx, secPrefOtg,
		                      ladder.modes[rung], scdc, dpcd, priCur, partnerCur, compEff,
		                      probeStarted, probeGen, rung, ladder.count, edid, edidLen,
		                      frlBudget, slotOut, &rungFail)) {
			if (rung > 0u) {
				RDNA4LOG("dual-display: fallback rung %u/%u succeeded on %s%u (%ux%u@%ukHz)",
				         rung + 1u, ladder.count,
				         activeCand.isDp ? "AUX" : "DDC",
				         activeCand.isDp ? activeCand.auxLine : activeCand.ddcLine,
				         ladder.modes[rung].timing.width,
				         ladder.modes[rung].timing.height,
				         ladder.modes[rung].pixelClockKhz);
			}
			return true;
		}
		if (failReasonOut) *failReasonOut = rungFail;
		if (rungFail == rdna4hdmiauto::Reason::MmioUnavailable) {
			if (abortLoopOut) *abortLoopOut = true;
			return false;
		}
		const bool postHpd = rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(activeCand.hpd));
		const uint64_t postNowMs = now_ns() / 1000000ULL;
		const uint64_t postElapsed = (postNowMs >= fallbackStartMs) ? (postNowMs - fallbackStartMs) : 0ULL;
		const bool postStop = (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) ||
		                      garnet_primary_fb_transitions_blocked();
		if (rdna4hdmiauto::should_abort_secondary_fallback(
		        postHpd, rungFail, postElapsed, rdna4hdmiauto::kSecondaryFallbackBudgetMs, postStop)) {
			RDNA4LOG("dual-display: aborting fallback on %s%u after rung %u/%u (reason=%s hpd=%u elapsed=%llums)",
			         activeCand.isDp ? "AUX" : "DDC", activeCand.isDp ? activeCand.auxLine : activeCand.ddcLine,
			         rung + 1u, ladder.count, rdna4hdmiauto::reason_name(rungFail),
			         postHpd ? 1u : 0u, static_cast<unsigned long long>(postElapsed));
			return false;
		}
		if (rung + 1u < ladder.count) {
			RDNA4LOG("dual-display: stepping down %s%u after rung %u/%u failed (%s, elapsed=%llums)",
			         activeCand.isDp ? "AUX" : "DDC", activeCand.isDp ? activeCand.auxLine : activeCand.ddcLine,
			         rung + 1u, ladder.count, rdna4hdmiauto::reason_name(rungFail),
			         static_cast<unsigned long long>(postElapsed));
		}
	}
	return false;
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
	uint32_t probeGen = 0u;
	bool probeStarted = false;
	if (isHpdReprobe && gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		if (!gAutoSm.poll_reprobe_due(now_ns() / 1000000ULL)) {
			IOLockUnlock(gAutoLock);
			return;
		}
		probeGen = gAutoSm.probeGen;
		probeStarted = true;
		IOLockUnlock(gAutoLock);
	}

	do {
		if (bind(owner) != 0u) {
			IOLockLock(gAutoLock);
			ensure_sm_inited_locked();
			if (!probeStarted || gAutoSm.can_commit_probe(probeGen)) {
				gAutoSm.complete_probe({}, {}, false, false, rdna4hdmiauto::Reason::PrimaryNotReady);
			}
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

		// Capture live primary OTG timing, clock, BPC, and transport for multi-head planning.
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
		const uint32_t priOptcSrc = (primaryOtg < DCN41_NUM_PIPES)
		    ? dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2OptcDataSrcSel +
		                          primaryOtg * rdna4modeset::kSeg2OdmStride)
		    : 0u;
		const rdna4hdmiauto::PrimaryPipeTopology priTopo =
		    rdna4hdmiauto::decode_primary_pipe_topology(primaryOtg, priOptcSrc);

		uint8_t priBpc = 8u;
		bool priDscActive = false;
		uint8_t priDscSlicesH = 0u;
		uint16_t priDscBppX16 = 0u;
		if (priFound && priOut.isDp && priDig < 4u) {
			const uint32_t pf = dcn_rreg(
			    &gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dp0PixelFormat + priDig * rdna4modeset::kSeg2DigStride);
			if (pf != 0xFFFFFFFFu) {
				priBpc = rdna4modeset::decodeDpPixelFormatBpc(pf);
				if ((pf & 1u) != 0u && priTopo.primaryPipe < DCN41_NUM_PIPES) {
					const uint32_t dscBase = priTopo.primaryPipe * rdna4modeset::kSeg2DscStride;
					const uint32_t dscCfg0 = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dscc0Cfg0 + dscBase);
					const uint32_t dscPps1 = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dscc0Pps0 + dscBase + 1u);
					if (dscCfg0 != 0xFFFFFFFFu && dscPps1 != 0xFFFFFFFFu) {
						const uint32_t perOpp = ((dscCfg0 >> 4u) & 3u) + 1u;
						priDscActive = true;
						priDscSlicesH = static_cast<uint8_t>(priTopo.odmActive ? (perOpp * 2u) : perOpp);
						priDscBppX16 = static_cast<uint16_t>(dscPps1 & 0x3FFu);
					}
				}
			}
		} else if (priFound && !priOut.isDp && priDig < 4u) {
			const uint32_t hdmiCtrl = dcn_rreg(
			    &gDcn, gDcn.seg[2] + rdna4hdmi::kSeg2Dig0HdmiControl + priDig * rdna4modeset::kSeg2DigStride);
			if (hdmiCtrl != 0xFFFFFFFFu) {
				priBpc = rdna4hdmi::decode_hdmi_control_bpc(hdmiCtrl);
			}
		}
		const rdna4hdmiauto::PrimaryLiveTiming priLive = rdna4hdmiauto::normalize_primary_live_timing(
		    priFound ? priOut.isDp : true, priW, priH, priHTot, priVTot, priClkHz, priBpc);

		rdna4hdmiauto::SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t routeCount = build_routes_from_vfct(
		    owner, primaryOtg, priDig, priLink, priHpd, routes);

		rdna4atom::FrlEncoderBudget frlBudget {};
		const uint32_t priDetPipe = (priTopo.primaryPipe < DCN41_NUM_PIPES) ? priTopo.primaryPipe : primaryOtg;

		PrimaryPlanContext pctx {};
		pctx.primaryOtg = primaryOtg;
		pctx.priDetPipe = priDetPipe;
		pctx.priDig = priDig;
		pctx.priHpd = priHpd;
		pctx.priTopo = priTopo;
		pctx.priLive = priLive;
		pctx.priDscActive = priDscActive;
		pctx.priDscSlicesH = priDscSlicesH;
		pctx.priDscBppX16 = priDscBppX16;
		pctx.primaryIsHdmiFrl =
		    priFound && !priOut.isDp && priLive.pixelClockKhz > rdna4hdmiauto::kHdmiTmdsSafeCeilingKhz;

		// Snapshot already-active secondary displays so multi-display bringup/hotplug
		// preserves existing heads and allocates distinct pipes/displayIndex slots.
		ActiveSecondarySlot activeSnap[kMaxSecondarySlots] {};
		uint32_t activeSnapCount = 0u;
		uint32_t usedOtgsMask = 0u;
		uint32_t usedDigsMask = 0u;
		uint32_t usedLinksMask = 0u;
		uint32_t usedHpdsMask = 0u;
		uint32_t usedDispIdxMask = 0u;
		if (primaryOtg < DCN41_NUM_PIPES) usedOtgsMask |= (1u << primaryOtg);
		if (priDetPipe < DCN41_NUM_PIPES) usedOtgsMask |= (1u << priDetPipe);
		if (priTopo.odmActive && priTopo.partnerPipe < DCN41_NUM_PIPES) {
			usedOtgsMask |= (1u << priTopo.partnerPipe);
		}
		if (priDig < 4u) usedDigsMask |= (1u << priDig);
		if (priLink < 4u) usedLinksMask |= (1u << priLink);
		if (priHpd < rdna4hpd::kMaxHpdPins) usedHpdsMask |= (1u << priHpd);

		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			if (!gActiveSlots[i].active) continue;
			const ActiveSecondarySlot &sl = gActiveSlots[i];
			activeSnap[activeSnapCount++] = sl;
			if (sl.otg < DCN41_NUM_PIPES) usedOtgsMask |= (1u << sl.otg);
			if (sl.hubp < DCN41_NUM_PIPES) usedOtgsMask |= (1u << sl.hubp);
			if (sl.route.dig < 4u) usedDigsMask |= (1u << sl.route.dig);
			if (sl.route.link < 4u) usedLinksMask |= (1u << sl.route.link);
			if (sl.route.hpd < rdna4hpd::kMaxHpdPins) usedHpdsMask |= (1u << sl.route.hpd);
			if (sl.displayIndex >= 1u && sl.displayIndex <= kMaxSecondarySlots) {
				usedDispIdxMask |= (1u << sl.displayIndex);
			}
		}
		IOLockUnlock(gAutoLock);

		bool anyConnected = (activeSnapCount > 0u);
		uint32_t preparedSecDetSegs = 0u;
		bool broughtUpNew = false;
		uint32_t newlyBroughtUpHpdMask = 0u;
		rdna4hdmiauto::Reason lastFail = rdna4hdmiauto::Reason::Unplugged;

		for (uint32_t idx = 0u; idx < routeCount; ++idx) {
			if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
			    garnet_primary_fb_transitions_blocked()) {
				break;
			}
			{
				IOLockLock(gAutoLock);
				const bool s3Susp = gAutoSmInited && gAutoSm.s3Suspended;
				IOLockUnlock(gAutoLock);
				if (s3Susp) break;
			}
			const auto &cand = routes[idx];
			if (rdna4hdmiauto::route_conflicts_primary(cand, primaryOtg, priDig, priLink, priHpd)) {
				lastFail = rdna4hdmiauto::Reason::PrimaryCollision;
				continue;
			}
			if ((cand.dig < 4u && (usedDigsMask & (1u << cand.dig)) != 0u) ||
			    (cand.link < 4u && (usedLinksMask & (1u << cand.link)) != 0u) ||
			    (cand.hpd < rdna4hpd::kMaxHpdPins && (usedHpdsMask & (1u << cand.hpd)) != 0u)) {
				continue;
			}
			const uint32_t hpdReg = read_hpd_sense_ro(cand.hpd);
			if (!rdna4hpd::hpd_sense_connected(hpdReg)) continue;
			anyConnected = true;

			uint32_t dispIdx = 0u;
			if (cand.displayIndex >= 1u && cand.displayIndex <= kMaxSecondarySlots &&
			    (usedDispIdxMask & (1u << cand.displayIndex)) == 0u) {
				dispIdx = cand.displayIndex;
			} else {
				for (uint32_t d = 1u; d <= kMaxSecondarySlots; ++d) {
					if ((usedDispIdxMask & (1u << d)) == 0u) {
						dispIdx = d;
						break;
					}
				}
			}
			if (dispIdx == 0u || (1u + activeSnapCount) >= rdna4multi::kMaxDisplays) {
				break;
			}

			uint32_t secPrefOtg = rdna4multi::kPipeNone;
			if (cand.otg < rdna4det::kNumPipes && (usedOtgsMask & (1u << cand.otg)) == 0u) {
				secPrefOtg = cand.otg;
			} else {
				for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
					if ((usedOtgsMask & (1u << p)) == 0u) {
						secPrefOtg = p;
						break;
					}
				}
			}
			if (secPrefOtg == rdna4multi::kPipeNone) {
				RDNA4LOG("dual-display: no free OTG/pipe remaining for connector HPD%u", cand.hpd);
				lastFail = rdna4hdmiauto::Reason::PipeBringupFailed;
				break;
			}

			if (!probeStarted) {
				bool entered = false;
				IOLockLock(gAutoLock);
				ensure_sm_inited_locked();
				entered = gAutoSm.begin_boot_probe(/*primaryReady=*/true, /*hpdHigh=*/true);
				if (entered) {
					gAutoSm.set_probing_hpd(cand.hpd);
					probeGen = gAutoSm.probeGen;
					probeStarted = true;
				}
				IOLockUnlock(gAutoLock);
				if (!entered && activeSnapCount == 0u) {
					lastFail = rdna4hdmiauto::Reason::Busy;
					break;
				}
				if (entered) publish_sm_properties(owner);
			} else {
				IOLockLock(gAutoLock);
				if (gAutoSm.can_commit_probe(probeGen)) {
					gAutoSm.set_probing_hpd(cand.hpd);
				}
				IOLockUnlock(gAutoLock);
			}

			ActiveSecondarySlot slot {};
			bool abortLoop = false;
			if (probe_and_bringup_candidate(owner, pctx, activeSnap, activeSnapCount,
			                                cand, dispIdx, secPrefOtg, probeStarted, probeGen,
			                                &preparedSecDetSegs, frlBudget, &slot, &lastFail, &abortLoop)) {
				IOLockLock(gAutoLock);
				gActiveSlots[dispIdx - 1u] = slot;
				IOLockUnlock(gAutoLock);

				if (activeSnapCount < kMaxSecondarySlots) {
					activeSnap[activeSnapCount++] = slot;
				}
				if (slot.otg < DCN41_NUM_PIPES) usedOtgsMask |= (1u << slot.otg);
				if (slot.hubp < DCN41_NUM_PIPES) usedOtgsMask |= (1u << slot.hubp);
				if (slot.route.dig < 4u) usedDigsMask |= (1u << slot.route.dig);
				if (slot.route.link < 4u) usedLinksMask |= (1u << slot.route.link);
				if (slot.route.hpd < rdna4hpd::kMaxHpdPins) {
					usedHpdsMask |= (1u << slot.route.hpd);
					newlyBroughtUpHpdMask |= (1u << slot.route.hpd);
				}
				usedDispIdxMask |= (1u << dispIdx);
				broughtUpNew = true;
			} else if (abortLoop) {
				break;
			}
		}

		if (lastFail == rdna4hdmiauto::Reason::MmioUnavailable) {
			IOLockLock(gAutoLock);
			if (probeStarted && gAutoSm.can_commit_probe(probeGen))
				gAutoSm.complete_probe({}, {}, false, false, lastFail, now_ns() / 1000000ULL);
			IOLockUnlock(gAutoLock);
			break;
		}

		// Verify live HPD for every newly brought-up slot before committing SM state.
		uint32_t abortHpdMask = 0u;
		for (uint32_t i = 0u; i < activeSnapCount; ++i) {
			const uint32_t h = activeSnap[i].route.hpd;
			if (h < rdna4hpd::kMaxHpdPins && ((newlyBroughtUpHpdMask & (1u << h)) != 0u)) {
				if (!rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(h))) {
					abortHpdMask |= (1u << h);
				}
			}
		}

		bool needAbortTeardown = false;
		const uint64_t commitNowMs = now_ns() / 1000000ULL;

		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		const bool stopOrBlocked =
		    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
		    garnet_primary_fb_transitions_blocked();
		const bool commitAllowed =
		    !stopOrBlocked &&
		    (!probeStarted || gAutoSm.can_commit_probe(probeGen)) &&
		    !gAutoTeardownPending;

		if (!commitAllowed && newlyBroughtUpHpdMask != 0u) {
			abortHpdMask |= newlyBroughtUpHpdMask;
		}
		if (abortHpdMask != 0u) {
			needAbortTeardown = true;
			gAutoTeardownInProgress = true;
		}

		// Find first remaining live secondary display (excluding any slated for abort teardown).
		rdna4hdmiauto::SecondaryRoute repRoute {};
		rdna4hdmiauto::HdmiNegotiatedMode repMode {};
		uint32_t remainingLive = 0u;
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			if (!gActiveSlots[i].active) continue;
			const uint32_t h = gActiveSlots[i].route.hpd;
			if (h < 32u && ((abortHpdMask & (1u << h)) != 0u)) continue;
			if (remainingLive == 0u) {
				repRoute = gActiveSlots[i].route;
				repMode = gActiveSlots[i].mode;
			}
			++remainingLive;
		}

		if (remainingLive > 0u) {
			if (probeStarted && gAutoSm.can_commit_probe(probeGen)) {
				gAutoSm.complete_probe(repRoute, repMode, /*hwBringupOk=*/true,
				                       /*nubOk=*/true, rdna4hdmiauto::Reason::Ok, commitNowMs);
			}
			format_active_summary_locked();
		} else if (!anyConnected) {
			if (probeStarted) {
				if (gAutoSm.can_commit_probe(probeGen)) {
					gAutoSm.complete_probe({}, {}, false, false, rdna4hdmiauto::Reason::Unplugged, commitNowMs);
				}
			} else if (!gAutoReprobePending && !gAutoSm.reprobePending &&
			           gAutoSm.state != rdna4hdmiauto::DualDisplayState::Active &&
			           gAutoSm.state != rdna4hdmiauto::DualDisplayState::DpmsOff) {
				(void)gAutoSm.begin_boot_probe(/*primaryReady=*/true, /*hpdHigh=*/false);
			}
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		} else {
			if (broughtUpNew && abortHpdMask != 0u && probeStarted && gAutoSm.can_commit_probe(probeGen)) {
				(void)gAutoSm.on_hpd_event(false, commitNowMs);
			} else if (!probeStarted || gAutoSm.can_commit_probe(probeGen)) {
				gAutoSm.complete_probe({}, {}, false, false, lastFail, commitNowMs);
			}
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		}
		IOLockUnlock(gAutoLock);

		if (needAbortTeardown) {
			teardown_secondary_slots(owner, abortHpdMask, /*refreshPipes=*/true);
			IOLockLock(gAutoLock);
			gAutoTeardownInProgress = false;
			IOLockUnlock(gAutoLock);
		}

		uint32_t finalActiveCount = 0u;
		IOLockLock(gAutoLock);
		finalActiveCount = count_active_slots_locked();
		IOLockUnlock(gAutoLock);
		if (finalActiveCount == 0u) {
			// Restore primary DET0 whenever zero secondary displays remain active.
			garnet_primary_fb_notify_secondary_inactive(owner);
		}
	} while (false);

	publish_sm_properties(owner);
}

void check_active_secondary_dp_link(GarnetDriver *owner) {
	if (!owner || !gAutoLock || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return;
	}
	ActiveSecondarySlot dpSlots[kMaxSecondarySlots] {};
	uint32_t dpCount = 0u;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	const uint32_t mask = gPendingCheckLinkHpdMask;
	gPendingCheckLinkHpdMask = 0u;
	for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
		if (!gActiveSlots[i].active || !gActiveSlots[i].route.isDp || !gActiveSlots[i].mode.isDp) continue;
		const uint32_t h = gActiveSlots[i].route.hpd;
		if (mask == 0u || (h < 32u && ((mask & (1u << h)) != 0u))) {
			dpSlots[dpCount++] = gActiveSlots[i];
		}
	}
	IOLockUnlock(gAutoLock);
	if (dpCount == 0u || bind(owner) != 0u) return;

	for (uint32_t i = 0u; i < dpCount; ++i) {
		const rdna4hdmiauto::SecondaryRoute activeRt = dpSlots[i].route;
		const uint8_t activeLanes = dpSlots[i].mode.dpLanes;
		if (activeLanes == 0u || activeLanes > 4u) continue;
		// Abort link-status AUX read immediately if HPD already dropped.
		if (!rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(activeRt.hpd))) continue;

		uint8_t laneSt[3] {};
		rdna4hdmiauto::SecondaryDpLinkCheck linkChk = rdna4hdmiauto::SecondaryDpLinkCheck::AuxError;
		{
			rdna4_display_fast_txn fastTxn(false);
			if (!fastTxn.ok) continue;
			SecDpHwCookie ck { owner, rdna4hdmiauto::active_output_for_route(activeRt, false), nullptr, 0u, 0u };
			const rdna4aux::Io auxIo = make_sec_aux_io(&ck);
			linkChk = rdna4hdmiauto::probe_secondary_dp_link_status(
			    auxIo, activeRt.auxLine, activeRt.hpd, activeLanes, laneSt);
		}
		if (linkChk != rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost) continue;

		RDNA4LOG("dual-display: DP secondary IRQ_HPD link loss detected on AUX%u (dpcd=%#02x/%#02x/%#02x); recovering",
		         activeRt.auxLine, laneSt[0], laneSt[1], laneSt[2]);
		const bool hpdStillHigh = rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(activeRt.hpd));
		const uint64_t nowMs = now_ns() / 1000000ULL;
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		const uint32_t activeCount = count_active_slots_locked();
		if (activeRt.hpd < 32u) gPendingTeardownHpdMask |= (1u << activeRt.hpd);
		gAutoTeardownPending = true;
		if (activeCount <= 1u && gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active) {
			(void)gAutoSm.on_hpd_event(false, nowMs, false);
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
			if (hpdStillHigh &&
			    gAutoSm.on_hpd_event(true, nowMs, false) == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
				gAutoReprobePending = true;
			}
		} else if (hpdStillHigh) {
			if (gAutoSm.on_hpd_event_for_pin(activeRt.hpd, true, nowMs, false, true) ==
			    rdna4hdmiauto::HpdAction::ScheduleReprobe) {
				gAutoReprobePending = true;
			}
		}
		IOLockUnlock(gAutoLock);
	}
}

void auto_worker_main(void *arg, wait_result_t) {
	GarnetDriver *owner = static_cast<GarnetDriver *>(arg);
	for (;;) {
		bool doTeardown = false;
		uint32_t tearMask = 0xFFFFFFFFu;
		bool doCheckLink = false;
		bool doBootProbe = false;
		bool doReprobe = false;
		uint64_t waitMs = 0ULL;

		IOLockLock(gAutoLock);
		if (!owner || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
			gAutoWorkerRunning = false;
			IOLockUnlock(gAutoLock);
			break;
		}
		ensure_sm_inited_locked();
		if (gAutoReprobePending && !gAutoSm.reprobePending) {
			gAutoReprobePending = false;
		}
		if (gAutoTeardownPending) {
			gAutoTeardownPending = false;
			tearMask = (gPendingTeardownHpdMask != 0u) ? gPendingTeardownHpdMask : 0xFFFFFFFFu;
			gPendingTeardownHpdMask = 0u;
			gAutoTeardownInProgress = true;
			doTeardown = true;
		} else if (gAutoCheckLinkPending) {
			gAutoCheckLinkPending = false;
			doCheckLink = true;
		} else if (gAutoBootProbePending) {
			gAutoBootProbePending = false;
			doBootProbe = true;
		} else if (gAutoReprobePending) {
			const uint64_t nowMs = now_ns() / 1000000ULL;
			if (nowMs < gAutoSm.reprobeEarliestMs) {
				waitMs = gAutoSm.reprobeEarliestMs - nowMs;
			} else {
				gAutoReprobePending = false;
				doReprobe = true;
			}
		} else {
			gAutoWorkerRunning = false;
			IOLockUnlock(gAutoLock);
			break;
		}
		IOLockUnlock(gAutoLock);

		if (waitMs > 0ULL) {
			const uint32_t sliceMs = (waitMs > 10ULL) ? 10u : static_cast<uint32_t>(waitMs);
			IOSleep(sliceMs);
			continue;
		}
		if (doTeardown) {
			teardown_secondary_slots(owner, tearMask, /*refreshPipes=*/true);
			uint32_t remaining = 0u;
			IOLockLock(gAutoLock);
			gAutoTeardownInProgress = false;
			remaining = count_active_slots_locked();
			IOLockUnlock(gAutoLock);
			publish_sm_properties(owner);
			if (remaining == 0u) {
				garnet_primary_fb_notify_secondary_inactive(owner);
			}
		} else if (doCheckLink) {
			check_active_secondary_dp_link(owner);
		} else if (doBootProbe) {
			run_probe_and_bringup(owner, /*isHpdReprobe=*/false);
		} else if (doReprobe) {
			run_probe_and_bringup(owner, /*isHpdReprobe=*/true);
		}
	}

	if (owner) owner->release();
	__atomic_sub_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
}

// Caller holds gAutoLock and has already queued pending work.
// Increments gAutoThreadsAlive under gAutoLock so autoSecondaryShutdown() cannot
// race past a freshly claimed spawn before auto_worker_main starts.
bool claim_worker_spawn_locked() {
	if (gAutoWorkerRunning || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		return false;
	}
	gAutoWorkerRunning = true;
	__atomic_add_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
	return true;
}

void start_claimed_auto_worker(GarnetDriver *owner) {
	if (!owner || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		if (gAutoLock) {
			IOLockLock(gAutoLock);
			gAutoWorkerRunning = false;
			IOLockUnlock(gAutoLock);
		}
		__atomic_sub_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
		return;
	}
	owner->retain();
	thread_t th = nullptr;
	if (kernel_thread_start(&auto_worker_main, owner, &th) != KERN_SUCCESS) {
		owner->release();
		if (gAutoLock) {
			IOLockLock(gAutoLock);
			gAutoWorkerRunning = false;
			IOLockUnlock(gAutoLock);
		}
		__atomic_sub_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
		return;
	}
	thread_deallocate(th);
}

} // namespace

void autoBringupSecondary(GarnetDriver *owner) {
	if (!owner || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) return;
	ensure_auto_lock();
	if (!dualDisplayLatchedOn()) {
		publish_dual_props(owner, false, "off", "none", "disabled");
		return;
	}
	if (!gAutoLock) return;
	bool spawn = false;
	bool accepted = false;
	IOLockLock(gAutoLock);
	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) == 0u) {
		ensure_sm_inited_locked();
		gAutoBootProbePending = true;
		spawn = claim_worker_spawn_locked();
		accepted = true;
	}
	IOLockUnlock(gAutoLock);
	if (!accepted) return;
	publish_dual_props(owner, true, "probing", "none", "ok");
	if (spawn) {
		start_claimed_auto_worker(owner);
	}
}

void autoSecondaryOnHpd(GarnetDriver *owner, uint32_t hpd, bool senseHigh, bool isShortPulse) {
	if (!owner || !dualDisplayLatchedOn() || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) return;
	ensure_auto_lock();
	if (!gAutoLock) return;

	// Never react to primary display's HPD pin.
	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	rdna4aux::ActiveOutput priOut {};
	const bool priFound = read_primary_output_ro(primaryOtg, &priOut);
	const uint32_t priHpd = priFound ? priOut.hpd : 0xFFu;
	if (priFound && priHpd == hpd) return;

	bool otherNonPrimaryHigh = false;
	if (!senseHigh) {
		for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
			if (p == priHpd || p == hpd) continue;
			if (rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(p))) {
				otherNonPrimaryHigh = true;
				break;
			}
		}
	}

	// Runs inside GPU IH workloop callback: only update gAutoSm under leaf gAutoLock
	// and schedule the serialized async worker (never sleep or take fFbLock/SmuSeq/lease).
	const uint64_t nowMs = now_ns() / 1000000ULL;
	bool spawn = false;

	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	const bool pinActive = find_active_slot_by_hpd_locked(hpd);
	const uint32_t totalActive = count_active_slots_locked();
	if (!senseHigh && pinActive) {
		if (hpd < 32u) gPendingTeardownHpdMask |= (1u << hpd);
		gAutoTeardownPending = true;
		if (totalActive <= 1u) {
			(void)gAutoSm.on_hpd_event_for_pin(hpd, false, nowMs, false, otherNonPrimaryHigh);
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
			gAutoReprobePending = false;
			gAutoCheckLinkPending = false;
		}
		spawn = claim_worker_spawn_locked();
	} else if (senseHigh && isShortPulse && pinActive) {
		if (hpd < 32u) gPendingCheckLinkHpdMask |= (1u << hpd);
		gAutoCheckLinkPending = true;
		spawn = claim_worker_spawn_locked();
	} else {
		const rdna4hdmiauto::HpdAction act =
		    gAutoSm.on_hpd_event_for_pin(hpd, senseHigh, nowMs, isShortPulse, otherNonPrimaryHigh);
		if (act == rdna4hdmiauto::HpdAction::Teardown) {
			if (hpd < 32u) gPendingTeardownHpdMask |= (1u << hpd);
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
			gAutoReprobePending = false;
			gAutoCheckLinkPending = false;
			gAutoTeardownPending = true;
			spawn = claim_worker_spawn_locked();
		} else if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
			gAutoReprobePending = true;
			spawn = claim_worker_spawn_locked();
		} else if (act == rdna4hdmiauto::HpdAction::CheckLink) {
			if (hpd < 32u) gPendingCheckLinkHpdMask |= (1u << hpd);
			gAutoCheckLinkPending = true;
			spawn = claim_worker_spawn_locked();
		} else if (!senseHigh) {
			if (!gAutoSm.reprobePending) gAutoReprobePending = false;
			if (gAutoSm.state != rdna4hdmiauto::DualDisplayState::Active) gAutoCheckLinkPending = false;
		}
	}
	IOLockUnlock(gAutoLock);

	if (spawn) {
		start_claimed_auto_worker(owner);
	}
}

void autoSecondarySuspendForS3(GarnetDriver *owner) {
	if (!dualDisplayLatchedOn()) return;
	ensure_auto_lock();
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		gAutoBootProbePending = false;
		gAutoReprobePending = false;
		gAutoTeardownPending = false;
		gPendingTeardownHpdMask = 0u;
		gAutoCheckLinkPending = false;
		gPendingCheckLinkHpdMask = 0u;
		(void)gAutoSm.on_s3_suspend();
		IOLockUnlock(gAutoLock);

		// Drain any in-flight auto_worker_main iteration before tearing down secondary
		// hardware or letting performS3Suspend touch DCN/SMU.
		constexpr uint32_t kS3WorkerDrainMaxMs = 2000u;
		for (uint32_t waitedMs = 0u; waitedMs < kS3WorkerDrainMaxMs; ++waitedMs) {
			IOLockLock(gAutoLock);
			const bool running = gAutoWorkerRunning;
			IOLockUnlock(gAutoLock);
			if (!running) break;
			IOSleep(1);
		}
	}
	teardown_active_secondary(owner, /*refreshPipes=*/false);
	if (owner) publish_sm_properties(owner);
}

void autoSecondaryResumeFromS3(GarnetDriver *owner) {
	if (!owner || !dualDisplayLatchedOn()) return;
	ensure_auto_lock();
	if (!gAutoLock) return;

	bool anyHpdHigh = false;
	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	rdna4aux::ActiveOutput priOut {};
	const uint32_t priHpd = read_primary_output_ro(primaryOtg, &priOut) ? priOut.hpd : 0xFFu;
	for (uint32_t h = 0u; h < rdna4hpd::kMaxHpdPins; ++h) {
		if (h == priHpd) continue;
		if (rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(h))) {
			anyHpdHigh = true;
			break;
		}
	}

	const uint64_t nowMs = now_ns() / 1000000ULL;
	rdna4hdmiauto::HpdAction act = rdna4hdmiauto::HpdAction::None;
	bool spawn = false;
	IOLockLock(gAutoLock);
	act = gAutoSm.on_s3_resume(anyHpdHigh, nowMs);
	if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		gAutoReprobePending = true;
		spawn = claim_worker_spawn_locked();
	}
	IOLockUnlock(gAutoLock);

	if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		if (spawn) {
			start_claimed_auto_worker(owner);
		}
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
		          gAutoSm.state == rdna4hdmiauto::DualDisplayState::Probing ||
		          gAutoTeardownPending ||
		          gAutoTeardownInProgress ||
		          count_active_slots_locked() > 0u);
	}
	IOLockUnlock(gAutoLock);
	return active;
}

bool querySecondaryAgdcPortState(uint32_t displayIndex, rdna4_agdc_port_state *out) {
	if (!out || displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock) return false;
	bool found = false;
	IOLockLock(gAutoLock);
	const ActiveSecondarySlot &sl = gActiveSlots[displayIndex - 1u];
	if (sl.active) {
		*out = sl.agdcState;
		found = true;
	}
	IOLockUnlock(gAutoLock);
	return found;
}

void autoSecondaryResetStop() {
	ensure_auto_lock();
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		__atomic_store_n(&gAutoStopReq, 0u, __ATOMIC_RELEASE);
		IOLockUnlock(gAutoLock);
	} else {
		__atomic_store_n(&gAutoStopReq, 0u, __ATOMIC_RELEASE);
	}
}

void autoSecondaryShutdown() {
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
		gAutoTeardownPending = false;
		gPendingTeardownHpdMask = 0u;
		gAutoBootProbePending = false;
		gAutoReprobePending = false;
		gAutoCheckLinkPending = false;
		gPendingCheckLinkHpdMask = 0u;
		IOLockUnlock(gAutoLock);
	} else {
		__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
	}
	while (__atomic_load_n(&gAutoThreadsAlive, __ATOMIC_ACQUIRE) != 0u) {
		IOSleep(1);
	}
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			gActiveSlots[i] = ActiveSecondarySlot {};
		}
		strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		IOLockUnlock(gAutoLock);
	}
	GarnetDisplayNub::shutdownAll();
	teardownAllSecondaryPlanes(nullptr);
}

} // namespace rdna4dcn
