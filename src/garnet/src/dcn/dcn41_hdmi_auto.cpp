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

IOLock *gAutoLock = nullptr;
volatile uint32_t gAutoStopReq = 0u;
volatile uint32_t gAutoThreadsAlive = 0u;
rdna4hdmiauto::DualDisplayStateMachine gAutoSm {};
bool gAutoSmInited = false;
char gAutoModeStr[64] = "none";
uint32_t gActiveDispIndex = 0u;
uint32_t gActiveSecOtg = 0xFFFFFFFFu;
uint32_t gActiveSecHubp = 0xFFFFFFFFu;
bool gAutoWorkerRunning = false;
bool gAutoTeardownPending = false;
bool gAutoTeardownInProgress = false;
bool gAutoBootProbePending = false;
bool gAutoReprobePending = false;
bool gAutoCheckLinkPending = false;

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
	const char *transport = mode.isDp ? "DP" : (mode.isHdmiMode ? "HDMI-TMDS" : "DVI-TMDS");
	snprintf(out, 64u, "%ux%u@%uHz (8bpc SDR %s)",
	         mode.timing.width, mode.timing.height, hz, transport);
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

void disable_secondary_otg_hw(GarnetDriver *owner, uint32_t secOtg, uint32_t primaryOtg) {
	if (!owner || secOtg >= DCN41_NUM_PIPES || secOtg == primaryOtg ||
	    garnet_primary_fb_transitions_blocked() || bind(owner) != 0u) {
		return;
	}
	SecDpLeaseHolder lease;
	if (!lease.ensure()) return;
	SecDpHwCookie ck { owner, {}, &lease, 0u, 0u };
	rdna4det::Hw hw {};
	hw.cookie = &ck;
	hw.rdSeg2 = sec_dp_rd_seg2;
	hw.wrSeg2 = sec_dp_wr_seg2;
	hw.delayUs = sec_dp_delay_us;
	const bool ok = rdna4hdmiauto::disable_secondary_otg(hw, secOtg, primaryOtg);
	lease.release();
	if (!ok) {
		RDNA4LOG("dual-display: OTG%u disable timed out during secondary teardown", secOtg);
	}
}

void teardown_active_secondary(GarnetDriver *owner, bool refreshPipes) {
	uint32_t dispIdx = 0u;
	uint32_t secOtg = 0xFFFFFFFFu;
	uint32_t secHubp = 0xFFFFFFFFu;
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		dispIdx = gActiveDispIndex;
		secOtg = gActiveSecOtg;
		secHubp = gActiveSecHubp;
		gActiveDispIndex = 0u;
		gActiveSecOtg = 0xFFFFFFFFu;
		gActiveSecHubp = 0xFFFFFFFFu;
		IOLockUnlock(gAutoLock);
	}
	if (secOtg < DCN41_NUM_PIPES) {
		vblInvalidateOtg(secOtg);
	}
	if (dispIdx >= 1u && dispIdx <= GARNET_DISP_INDEX_MAX) {
		GarnetDisplayNub::withdraw(dispIdx);
		if (refreshPipes) {
			(void)rdna4disp_refresh_pipes();
		}
		(void)teardownSecondaryPlane(owner, dispIdx);
	}
	if (secOtg < DCN41_NUM_PIPES) {
		disable_secondary_otg_hw(owner, secOtg, garnet_primary_fb_active_otg());
	}
	const uint32_t rollbackPipe = (secHubp < rdna4det::kNumPipes) ? secHubp : secOtg;
	if (rollbackPipe < rdna4det::kNumPipes) {
		rollback_secondary_det_hw(owner, rollbackPipe);
	}
}

__attribute__((noinline))
bool probe_secondary_dp_sink(GarnetDriver *owner,
                             const rdna4hdmiauto::SecondaryRoute &cand,
                             uint8_t edid[256],
                             uint32_t *edidLenOut,
                             rdna4aux::DpcdCaps *dpcdOut,
                             rdna4hdmiauto::HdmiNegotiatedMode *modeOut) {
	*edidLenOut = 0u;
	*dpcdOut = rdna4aux::DpcdCaps {};
	*modeOut = rdna4hdmiauto::HdmiNegotiatedMode {};

	SecDpHwCookie ck { owner, rdna4hdmiauto::active_output_for_route(cand, false), nullptr, 0u, 0u };
	const rdna4aux::Io auxIo = make_sec_aux_io(&ck);
	const rdna4ddcpad::DdcPadHw padHw = make_sec_pad_hw(&ck);

	// 1. Short exclusive lease ONLY for shared GPIO AUX pad routing restoration.
	{
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			modeOut->reason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		(void)rdna4hpd::restore_aux_routing(padHw, auxIo, cand.auxLine, cand.hpd);
	}

	// 2. Shared fast lease for secondary AUX EDID + DPCD transactions so primary scanout
	//    and IH VBL/HPD ACKs continue concurrently without exclusive lease stalls.
	{
		rdna4_display_fast_txn fastTxn(false);
		if (!fastTxn.ok) {
			modeOut->reason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		size_t edidBytesRead = 0u;
		const uint32_t er = rdna4aux::readEdidOverAux(auxIo, cand.auxLine, cand.hpd, edid, 2u, &edidBytesRead);
		if (er != rdna4aux::kOk || edidBytesRead < 128u || !rdna4edidmodes::baseBlockValid(edid)) {
			modeOut->reason = rdna4hdmiauto::Reason::BadEdid;
			return false;
		}
		*edidLenOut = (edidBytesRead >= GARNET_DISP_EDID_BYTES && edid[126] != 0u) ? GARNET_DISP_EDID_BYTES : 128u;
		if (*edidLenOut == 128u) bzero(edid + 128u, 128u);

		if (rdna4aux::readDpcdCaps(auxIo, cand.auxLine, cand.hpd, dpcdOut) != rdna4aux::kOk || !dpcdOut->valid) {
			modeOut->reason = rdna4hdmiauto::Reason::NoSafeMode;
			return false;
		}
	}

	*modeOut = rdna4hdmiauto::probe_and_select_dp_mode(edid, *edidLenOut, *dpcdOut, cand.maxLinkRateMbps);
	return modeOut->ok;
}

__attribute__((noinline))
bool probe_secondary_hdmi_sink(const rdna4hdmiauto::SecondaryRoute &cand,
                               uint8_t edid[256],
                               uint32_t *edidLenOut,
                               rdna4hdmiauto::ScdcProbe *scdcOut,
                               rdna4hdmiauto::HdmiNegotiatedMode *modeOut) {
	*edidLenOut = 0u;
	*scdcOut = rdna4hdmiauto::ScdcProbe {};
	*modeOut = rdna4hdmiauto::HdmiNegotiatedMode {};

	uint32_t es = RDNA4DR_BUSY;
	{
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			modeOut->reason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		es = dcn_ddc_edid_read(cand.ddcLine, edid);
	}
	if (es != RDNA4DR_OK || !rdna4edidmodes::baseBlockValid(edid)) {
		RDNA4LOG("dual-display: DDC%u EDID read failed (status %u)", cand.ddcLine, es);
		modeOut->reason = rdna4hdmiauto::Reason::BadEdid;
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

	*modeOut = rdna4hdmiauto::probe_and_select_hdmi_mode(edid, edidLen, *scdcOut, /*preferAbi2Profile=*/false);
	return modeOut->ok;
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
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::PipeBringupFailed;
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

	if (gAutoLock) {
		IOLockLock(gAutoLock);
		gActiveDispIndex = displayIndex;
		gActiveSecOtg = plane.otg;
		gActiveSecHubp = plane.pipe;
		IOLockUnlock(gAutoLock);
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
                                    uint32_t primaryOtg,
                                    const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                    const rdna4hdmiauto::ScdcProbe &scdc,
                                    const rdna4aux::DpcdCaps &dpcd,
                                    bool allowFrl,
                                    const rdna4multi::MultiHeadPlan &mhPlan,
                                    const uint8_t edid[256],
                                    uint32_t edidLen,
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
		uint8_t trainedRate = 0u;
		rdna4hdmiauto::SecondaryDpBringupDiag diag {};
		const bool dpOk = rdna4hdmiauto::bringup_secondary_dp_link(
		    dpHw, resolved, dpcd, mode, dprefClkHz, &trainedRate, &diag);
		lease.release();
		if (!dpOk) {
			disable_secondary_otg_hw(owner, secPipe->otg, primaryOtg);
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
			// When switch_hdmi_mode already rolled back cold-start clocks/OTG, avoid
			// polling a clock-gated OTG again.
			if (!sw.rolledBack) {
				disable_secondary_otg_hw(owner, secPipe->otg, primaryOtg);
			}
			return (sw.status == rdna4hdmi::HdmiSwitchStatus::ClockDmubFailed)
			           ? rdna4hdmiauto::Reason::DmubFailed
			           : rdna4hdmiauto::Reason::PipeBringupFailed;
		}
		RDNA4LOG("dual-display: HDMI secondary link trained on OTG%u DIG%u DDC%u (%ux%u@%ukHz, 8bpc SDR)",
		         secPipe->otg, secPipe->dig, route.ddcLine,
		         mode.timing.width, mode.timing.height, mode.pixelClockKhz);
	}

	// 2. Program multi-head CRB/DET budget only once the secondary link is live.
	const rdna4det::Status crbSt = applyMultiHeadCrbPlan(owner, mhPlan);
	if (crbSt != rdna4det::kOk) {
		RDNA4LOG("dual-display: applyMultiHeadCrbPlan failed (status=%u)", static_cast<unsigned>(crbSt));
		disable_secondary_otg_hw(owner, secPipe->otg, primaryOtg);
		return rdna4hdmiauto::Reason::CrbBudgetInsufficient;
	}

	// 3. Bring up secondary scanout plane and publish GarnetDisplayNub (displayIndex 1).
	rdna4hdmiauto::Reason pubFail = rdna4hdmiauto::Reason::Ok;
	const bool ready = publish_secondary_plane_and_nub(
	    owner, route, *secPipe, primaryOtg, mode, edid, edidLen, GARNET_DISP_INDEX, &pubFail);
	if (!ready) {
		disable_secondary_otg_hw(owner, secPipe->otg, primaryOtg);
		rollback_secondary_det_hw(owner, secPipe->hubp);
	}
	if (hubpAndNubReadyOut) *hubpAndNubReadyOut = ready;
	return ready ? rdna4hdmiauto::Reason::Ok : pubFail;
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

		// Parse AtomBIOS DisplayObjectInfo v1.5 + gpio_pin_lut v2.1 when VFCT ROM is available.
		rdna4atom::DisplayTopology atomTopo {};
		const uint8_t *romBytes = nullptr;
		uint32_t romSize = 0u;
		if (owner->validatedVfctRom(&romBytes, &romSize) && romBytes && romSize > 0u) {
			if (rdna4atom::parse_display_topology(romBytes, romSize, atomTopo)) {
				RDNA4LOG("dual-display: AtomBIOS topology %u connectors (%u DP, %u HDMI, gpio_lut=%u)",
				         atomTopo.count, atomTopo.dpCount, atomTopo.hdmiCount, atomTopo.hasGpioLut ? 1u : 0u);
			}
		}

		rdna4hdmiauto::SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t routeCount = rdna4hdmiauto::build_secondary_routes_from_topology(
		    atomTopo.valid ? &atomTopo : nullptr, primaryOtg, priDig, priLink, priHpd, routes);

		rdna4atom::FrlEncoderBudget frlBudget {};
		const bool primaryIsHdmiFrl =
		    priFound && !priOut.isDp && priLive.pixelClockKhz > rdna4hdmiauto::kHdmiTmdsSafeCeilingKhz;

		bool anyConnected = false;
		bool preparedPrimary = false;
		bool broughtUp = false;
		bool hubpAndNubReady = false;
		rdna4hdmiauto::Reason lastFail = rdna4hdmiauto::Reason::Unplugged;
		rdna4hdmiauto::SecondaryRoute chosenRoute {};
		rdna4hdmiauto::HdmiNegotiatedMode chosenMode {};

		for (uint32_t idx = 0u; idx < routeCount; ++idx) {
			if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) break;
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
			const uint32_t hpdReg = read_hpd_sense_ro(cand.hpd);
			if (!rdna4hpd::hpd_sense_connected(hpdReg)) continue;
			anyConnected = true;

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
				if (!entered) {
					lastFail = rdna4hdmiauto::Reason::Busy;
					break;
				}
				publish_sm_properties(owner);
			} else {
				IOLockLock(gAutoLock);
				if (gAutoSm.can_commit_probe(probeGen)) {
					gAutoSm.set_probing_hpd(cand.hpd);
				}
				IOLockUnlock(gAutoLock);
			}

			// 1. Read EDID + sink capabilities over AUX (DP) or DDC/SCDC (HDMI).
			uint8_t edid[256] {};
			uint32_t edidLen = 0u;
			rdna4hdmiauto::ScdcProbe scdc {};
			rdna4aux::DpcdCaps dpcd {};
			rdna4hdmiauto::HdmiNegotiatedMode mode {};
			const bool probed = cand.isDp
			    ? probe_secondary_dp_sink(owner, cand, edid, &edidLen, &dpcd, &mode)
			    : probe_secondary_hdmi_sink(cand, edid, &edidLen, &scdc, &mode);
			if (!probed || !mode.ok) {
				RDNA4LOG("dual-display: %s%u no safe mode (%s)",
				         cand.isDp ? "AUX" : "DDC",
				         cand.isDp ? cand.auxLine : cand.ddcLine,
				         rdna4hdmiauto::reason_name(mode.reason));
				lastFail = mode.reason;
				continue;
			}

			// 2. Prepare primary FB (disarm FAMS2/SubVP, pin UCLK, shrink expanded single-monitor
			//    DET0) before checking CRB compatibility and planning 2-head pipe/CRB topology.
			if (!preparedPrimary) {
				if (!garnet_primary_fb_prepare_for_secondary(owner, rdna4hdmiauto::kMinSecondaryDetSegs)) {
					RDNA4LOG("dual-display: primary FB prepare for secondary failed; keeping primary isolated");
					lastFail = rdna4hdmiauto::Reason::CrbBudgetInsufficient;
					break;
				}
				preparedPrimary = true;
			}

			const uint32_t priDetPipe = (priTopo.primaryPipe < DCN41_NUM_PIPES) ? priTopo.primaryPipe : primaryOtg;
			const uint32_t priDetRaw = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4det::kSeg2Det0Ctrl + priDetPipe);
			const uint32_t partnerDetRaw = priTopo.odmActive
			    ? dcn_rreg(&gDcn, gDcn.seg[2] + rdna4det::kSeg2Det0Ctrl + priTopo.partnerPipe)
			    : 0u;
			const uint32_t compRaw   = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4det::kSeg2CompbufCtrl);
			uint32_t priCur = 0u;
			uint32_t partnerCur = 0u;
			if (!rdna4hdmiauto::primary_det_compatible_for_secondary(priDetRaw,
			                                                         priTopo.odmActive,
			                                                         partnerDetRaw,
			                                                         compRaw,
			                                                         rdna4hdmiauto::kMinSecondaryDetSegs,
			                                                         rdna4hdmiauto::kMinPrimaryDetSegs,
			                                                         &priCur,
			                                                         &partnerCur)) {
				RDNA4LOG("dual-display: CRB/DET budget incompatible (priDet=%#010x partnerDet=%#010x odm=%u compbuf=%#010x); keeping primary isolated",
				         priDetRaw, partnerDetRaw, priTopo.odmActive ? 1u : 0u, compRaw);
				lastFail = rdna4hdmiauto::Reason::CrbBudgetInsufficient;
				continue;
			}
			const uint32_t compEff = ((compRaw & rdna4det::kDetSizeMask) > ((compRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift))
			                             ? (compRaw & rdna4det::kDetSizeMask)
			                             : ((compRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift);

			rdna4multi::DisplayRequest reqs[rdna4multi::kMaxDisplays] {};
			reqs[0].active = true;
			reqs[0].displayId = 1u;
			reqs[0].dig = (priDig < 4u) ? priDig : rdna4multi::kPipeNone;
			reqs[0].hpd = (priHpd < 4u) ? priHpd : 0u;
			reqs[0].preferredOtg = priDetPipe;
			reqs[0].preferredPartnerPipe = priTopo.odmActive ? priTopo.partnerPipe : rdna4multi::kPipeNone;
			reqs[0].pinnedPrimary = true;
			reqs[0].isDp = priLive.isDp;
			reqs[0].width = priLive.width;
			reqs[0].height = priLive.height;
			reqs[0].hTotal = priLive.hTotal;
			reqs[0].vTotal = priLive.vTotal;
			reqs[0].pixelClockKhz = priLive.pixelClockKhz;
			reqs[0].bpc = priLive.bpc;
			reqs[0].forceOdm2to1 = priTopo.odmActive;
			if (priDscActive && priDscSlicesH > 0u) {
				rdna4multi::DisplayRequest probeDsc = reqs[0];
				probeDsc.dscEnabled = true;
				probeDsc.dscSlicesH = priDscSlicesH;
				probeDsc.dscBppX16 = priDscBppX16;
				if (rdna4multi::validate_dsc_odm_alignment(probeDsc, priTopo.odmActive, nullptr)) {
					reqs[0].dscEnabled = true;
					reqs[0].dscSlicesH = priDscSlicesH;
					reqs[0].dscBppX16 = priDscBppX16;
				}
			}
			reqs[0].hasDmlDet = true;
			reqs[0].dmlDetSegs[0] = priCur;
			reqs[0].dmlDetSegs[1] = priTopo.odmActive ? partnerCur : 0u;

			uint32_t secPrefOtg = cand.otg;
			if (secPrefOtg == primaryOtg || secPrefOtg == priDetPipe ||
			    (priTopo.odmActive && secPrefOtg == priTopo.partnerPipe)) {
				secPrefOtg = rdna4multi::kPipeNone;
				for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
					if (p != primaryOtg && p != priDetPipe &&
					    (!priTopo.odmActive || p != priTopo.partnerPipe)) {
						secPrefOtg = p;
						break;
					}
				}
			}
			reqs[1].active = true;
			reqs[1].displayId = 2u;
			reqs[1].dig = cand.dig;
			reqs[1].hpd = cand.hpd;
			reqs[1].preferredOtg = secPrefOtg;
			reqs[1].pinnedPrimary = false;
			reqs[1].isDp = cand.isDp;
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
				RDNA4LOG("dual-display: planMultiHeadTopology rejected %s%u %ux%u@%ukHz (%s)",
				         cand.isDp ? "AUX" : "DDC",
				         cand.isDp ? cand.auxLine : cand.ddcLine,
				         mode.timing.width, mode.timing.height, mode.pixelClockKhz,
				         rdna4multi::alloc_status_name(mhPlan.status));
				lastFail = (mhPlan.status == rdna4multi::AllocStatus::CrbBudgetExceeded)
				               ? rdna4hdmiauto::Reason::CrbBudgetInsufficient
				               : rdna4hdmiauto::Reason::PipeBringupFailed;
				continue;
			}

			// 3. Enforce single HDMI FRL encoder limit across dual-HDMI outputs.
			const bool allowFrl = !cand.isDp && rdna4hdmiauto::allow_secondary_hdmi_frl(
			    frlBudget, primaryIsHdmiFrl, static_cast<uint8_t>(priDig), cand.dig,
			    hdmiFrlLatchedOn() && hdmiFrlPhyReady());

			// 4. Execute isolated secondary bringup + plane + GarnetDisplayNub publication,
			//    skipping hardware bringup if an unplug/teardown/S3 already cancelled this probe.
			bool probeStillValid = true;
			IOLockLock(gAutoLock);
			probeStillValid = gAutoSm.can_commit_probe(probeGen) && !gAutoTeardownPending;
			IOLockUnlock(gAutoLock);
			if (!probeStillValid) {
				if (allowFrl) frlBudget.release(cand.dig);
				lastFail = rdna4hdmiauto::Reason::Unplugged;
				break;
			}

			bool routeNubOk = false;
			const rdna4hdmiauto::Reason br = bringup_route(
			    owner, cand, primaryOtg, mode, scdc, dpcd, allowFrl, mhPlan, edid, edidLen, &routeNubOk);
			if (br == rdna4hdmiauto::Reason::Ok && routeNubOk) {
				chosenRoute = cand;
				chosenMode = mode;
				broughtUp = true;
				hubpAndNubReady = true;
				break;
			}
			if (allowFrl) frlBudget.release(cand.dig);
			lastFail = (br != rdna4hdmiauto::Reason::Ok) ? br : rdna4hdmiauto::Reason::NubPublishFailed;
		}

		bool needAbortTeardown = false;
		const bool liveHpdStillHigh =
		    broughtUp && rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(chosenRoute.hpd));

		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		if (broughtUp) {
			if (!liveHpdStillHigh && probeStarted && gAutoSm.can_commit_probe(probeGen)) {
				(void)gAutoSm.on_hpd_event(false, now_ns() / 1000000ULL);
			}
			const bool commitAllowed =
			    liveHpdStillHigh &&
			    probeStarted &&
			    gAutoSm.can_commit_probe(probeGen) &&
			    !gAutoTeardownPending &&
			    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) == 0u &&
			    !garnet_primary_fb_transitions_blocked();
			if (commitAllowed) {
				const rdna4hdmiauto::Reason finalReason =
				    hubpAndNubReady ? rdna4hdmiauto::Reason::Ok : rdna4hdmiauto::Reason::NubPublishFailed;
				gAutoSm.complete_probe(chosenRoute, chosenMode, /*hwBringupOk=*/true,
				                       /*nubOk=*/hubpAndNubReady, finalReason);
				if (gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active) {
					format_mode_string(chosenMode, gAutoModeStr);
				} else {
					strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
					needAbortTeardown = true;
					gAutoTeardownInProgress = true;
				}
			} else {
				strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
				needAbortTeardown = true;
				gAutoTeardownPending = false;
				gAutoTeardownInProgress = true;
			}
		} else if (!anyConnected) {
			if (probeStarted) {
				if (gAutoSm.can_commit_probe(probeGen)) {
					gAutoSm.complete_probe({}, {}, false, false, rdna4hdmiauto::Reason::Unplugged);
				}
			} else if (!gAutoReprobePending && !gAutoSm.reprobePending &&
			           gAutoSm.state != rdna4hdmiauto::DualDisplayState::Active &&
			           gAutoSm.state != rdna4hdmiauto::DualDisplayState::DpmsOff) {
				(void)gAutoSm.begin_boot_probe(/*primaryReady=*/true, /*hpdHigh=*/false);
			}
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		} else {
			if (!probeStarted || gAutoSm.can_commit_probe(probeGen)) {
				gAutoSm.complete_probe({}, {}, false, false, lastFail);
			}
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		}
		IOLockUnlock(gAutoLock);

		if (needAbortTeardown) {
			teardown_active_secondary(owner, /*refreshPipes=*/true);
			IOLockLock(gAutoLock);
			gAutoTeardownInProgress = false;
			IOLockUnlock(gAutoLock);
			garnet_primary_fb_notify_secondary_inactive(owner);
		} else if ((preparedPrimary || anyConnected) && !broughtUp) {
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
	rdna4hdmiauto::SecondaryRoute activeRt {};
	uint8_t activeLanes = 0u;
	bool activeDp = false;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	if (gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active &&
	    gAutoSm.activeRoute.isDp && gAutoSm.activeMode.isDp) {
		activeRt = gAutoSm.activeRoute;
		activeLanes = gAutoSm.activeMode.dpLanes;
		activeDp = true;
	}
	IOLockUnlock(gAutoLock);
	if (!activeDp || activeLanes == 0u || activeLanes > 4u || bind(owner) != 0u) return;

	uint8_t laneSt[3] {};
	rdna4hdmiauto::SecondaryDpLinkCheck linkChk = rdna4hdmiauto::SecondaryDpLinkCheck::AuxError;
	{
		rdna4_display_fast_txn fastTxn(false);
		if (!fastTxn.ok) return;
		SecDpHwCookie ck { owner, rdna4hdmiauto::active_output_for_route(activeRt, false), nullptr, 0u, 0u };
		const rdna4aux::Io auxIo = make_sec_aux_io(&ck);
		linkChk = rdna4hdmiauto::probe_secondary_dp_link_status(
		    auxIo, activeRt.auxLine, activeRt.hpd, activeLanes, laneSt);
	}
	if (linkChk != rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost) return;

	RDNA4LOG("dual-display: DP secondary IRQ_HPD link loss detected on AUX%u (dpcd=%#02x/%#02x/%#02x); recovering",
	         activeRt.auxLine, laneSt[0], laneSt[1], laneSt[2]);
	const bool hpdStillHigh = rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(activeRt.hpd));
	const uint64_t nowMs = now_ns() / 1000000ULL;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	if (gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active) {
		(void)gAutoSm.on_hpd_event(false, nowMs, false);
		strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		gAutoTeardownPending = true;
		if (hpdStillHigh &&
		    gAutoSm.on_hpd_event(true, nowMs, false) == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
			gAutoReprobePending = true;
		}
	}
	IOLockUnlock(gAutoLock);
}

void auto_worker_main(void *arg, wait_result_t) {
	GarnetDriver *owner = static_cast<GarnetDriver *>(arg);
	for (;;) {
		bool doTeardown = false;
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
			teardown_active_secondary(owner, /*refreshPipes=*/true);
			IOLockLock(gAutoLock);
			gAutoTeardownInProgress = false;
			IOLockUnlock(gAutoLock);
			publish_sm_properties(owner);
			garnet_primary_fb_notify_secondary_inactive(owner);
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
	if (!owner) return;
	ensure_auto_lock();
	if (!dualDisplayLatchedOn()) {
		publish_dual_props(owner, false, "off", "none", "disabled");
		return;
	}
	if (!gAutoLock) return;
	publish_dual_props(owner, true, "probing", "none", "ok");
	bool spawn = false;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	gAutoBootProbePending = true;
	spawn = claim_worker_spawn_locked();
	IOLockUnlock(gAutoLock);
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
	const rdna4hdmiauto::HpdAction act =
	    gAutoSm.on_hpd_event_for_pin(hpd, senseHigh, nowMs, isShortPulse, otherNonPrimaryHigh);
	if (act == rdna4hdmiauto::HpdAction::Teardown) {
		strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		gAutoReprobePending = false;
		gAutoCheckLinkPending = false;
		gAutoTeardownPending = true;
		spawn = claim_worker_spawn_locked();
	} else if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		gAutoReprobePending = true;
		spawn = claim_worker_spawn_locked();
	} else if (act == rdna4hdmiauto::HpdAction::CheckLink) {
		gAutoCheckLinkPending = true;
		spawn = claim_worker_spawn_locked();
	} else if (!senseHigh) {
		if (!gAutoSm.reprobePending) gAutoReprobePending = false;
		if (gAutoSm.state != rdna4hdmiauto::DualDisplayState::Active) gAutoCheckLinkPending = false;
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
		gAutoCheckLinkPending = false;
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
	uint32_t activeHpd = 0xFFu;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	if (gAutoSm.activeRoute.fromAtomBios || gAutoSm.activeRoute.disp2Inst != 0u) {
		activeHpd = gAutoSm.activeRoute.hpd;
	}
	IOLockUnlock(gAutoLock);

	if (activeHpd < rdna4hpd::kMaxHpdPins) {
		anyHpdHigh = rdna4hpd::hpd_sense_connected(read_hpd_sense_ro(activeHpd));
	} else {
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
		          gActiveSecOtg < DCN41_NUM_PIPES ||
		          gActiveDispIndex != 0u);
	}
	IOLockUnlock(gAutoLock);
	return active;
}

void autoSecondaryShutdown() {
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
		gAutoTeardownPending = false;
		gAutoBootProbePending = false;
		gAutoReprobePending = false;
		gAutoCheckLinkPending = false;
		IOLockUnlock(gAutoLock);
	} else {
		__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
	}
	while (__atomic_load_n(&gAutoThreadsAlive, __ATOMIC_ACQUIRE) != 0u) {
		IOSleep(1);
	}
	GarnetDisplayNub::shutdownAll();
	teardownAllSecondaryPlanes(nullptr);
}

} // namespace rdna4dcn
