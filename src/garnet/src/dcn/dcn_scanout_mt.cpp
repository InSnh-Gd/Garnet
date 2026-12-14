// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "dcn_scanout_mt.h"
#include "dcn_internal.hpp"
#include "dcn_vrr_pure.h"
#include "dcn41_fams2_pure.h"
#include "dcn41_gamma_hw.hpp"
#include "dcn41_regs.h"
#include "dcn_secondary_plane.h"
#include "GarnetDisplayNub.hpp"
#include "../GarnetDriverInternal.hpp"
#include "GarnetPrimaryFramebuffer.hpp"

namespace rdna4dcn {

namespace {

volatile uint32_t gScanFams2FaultPending = 0u;

struct ConsoleExactProps {
	uint32_t vmid;
	bool tmz;
	uint32_t flipType;
	uint32_t vpStart;
};

void read_console_exact(uint32_t hubp, ConsoleExactProps *out) {
	out->vmid = dcn_rreg(&gDcn, hubp_reg(kOffVmidSettings, hubp)) & 0xFu;
	out->tmz = (dcn_rreg(&gDcn, hubp_reg(kOffSurfControl, hubp)) & 0x1u) != 0u;
	out->flipType = (dcn_rreg(&gDcn, hubp_reg(kOffFlipControl, hubp)) >> 1) & 0x1u;
	out->vpStart = dcn_rreg(&gDcn, hubp_reg(kOffViewportStart, hubp));
}

constexpr uint32_t kSeg2Cnvc0PixFmt      = 0x0ccfu;
constexpr uint32_t kSeg2Cnvc0FmtCntl     = 0x0cd0u;
constexpr uint32_t kSeg2Cnvc0FcnvBiasR   = 0x0cd1u;
constexpr uint32_t kSeg2Cnvc0FcnvScaleR  = 0x0cd4u;
constexpr uint32_t kSeg2Cnvc0Alpha2Bit   = 0x0cddu;
constexpr uint32_t kSeg2CnvcStride       = 0x016bu;
constexpr uint32_t kOffHubpRetControl    = 0x066du;
constexpr uint32_t kHubpRetCbCrMask      = 0x00F00000u; // CROSSBAR_SRC_CB_B[21:20] | CROSSBAR_SRC_CR_R[23:22]
constexpr uint32_t kHubpRetArgbBar       = (2u << 20) | (3u << 22);
constexpr uint32_t kHubpRetAbgrBar       = (3u << 20) | (2u << 22);
constexpr uint32_t kCnvcFmtCntlStandard  = 0x24000100u; // ALPHA_EN=1, CROSSBAR R=0/G=1/B=2, CNVC_BYPASS=0, CNV16=0
constexpr uint32_t kCnvcFcnvScaleOne     = 0x0001F000u; // 1.0 in S1.6.12 FP19
constexpr uint32_t kCnvcAlpha2BitDefault = 0xFFAA5500u;

volatile uint32_t gPipeFmtMismatchLogged = 0u;
volatile uint32_t gOtgFmtMismatchLogged  = 0u;

uint32_t cnvc_reg(uint32_t baseOff, uint32_t pipe) {
	return gDcn.seg[2] + baseOff + pipe * kSeg2CnvcStride;
}

uint32_t cnvc_pix_fmt_reg(uint32_t pipe) {
	return cnvc_reg(kSeg2Cnvc0PixFmt, pipe);
}

uint32_t resolve_hubps_for_otg(uint32_t otg, uint32_t pipesOut[4]) {
	if (otg >= DCN41_NUM_PIPES) return 0u;
	constexpr uint32_t kSeg2Optc0DataSrcSel = 0x1acbu;
	constexpr uint32_t kSeg2OdmStride       = 0x0010u;
	const uint32_t srcSel = dcn_rreg(&gDcn, gDcn.seg[2] + kSeg2Optc0DataSrcSel + otg * kSeg2OdmStride);
	return rdna4scan::resolve_hubps_from_optc_src_sel(otg, srcSel, pipesOut, DCN41_NUM_PIPES);
}

uint32_t resolve_hubp_for_otg(uint32_t otg) {
	if (otg >= DCN41_NUM_PIPES) return 0xFFFFFFFFu;
	constexpr uint32_t kSeg2Optc0DataSrcSel = 0x1acbu;
	constexpr uint32_t kSeg2OdmStride       = 0x0010u;
	const uint32_t srcSel = dcn_rreg(&gDcn, gDcn.seg[2] + kSeg2Optc0DataSrcSel + otg * kSeg2OdmStride);
	return rdna4scan::resolve_hubp_from_optc_src_sel(otg, srcSel, DCN41_NUM_PIPES);
}

void clear_pending_fams2_fault() {
	if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
}

// Forward active primary HUBP address-only flips to DMCUB FAMS2 v2.1 outside gScan.lock.
bool scan_fams2_passthrough_flip(uint32_t activeOtg, uint64_t targetMc) {
	const uint32_t routeBits = dcn_fams2_flip_route();
	if ((routeBits & 0x80000000u) == 0u) {
		return true;
	}
	const uint8_t routeOtg = static_cast<uint8_t>((routeBits >> 8) & 0xFFu);
	const uint32_t pipeMask = routeBits & 0xFFu;
	if (routeOtg != activeOtg || activeOtg >= 4u || pipeMask != (1u << activeOtg)) {
		RDNA4LOG("rdna4scan: fams2 route mismatch route=%#x activeOtg=%u", routeBits, activeOtg);
		return false;
	}
	dcn41_dmub_cmd pkt {};
	if (!rdna4fams2::build_graphics_flip(pkt, routeOtg, pipeMask, targetMc, 0ULL, false)) {
		RDNA4LOG("rdna4scan: fams2 flip packet build failed mc=%#llx", static_cast<unsigned long long>(targetMc));
		return false;
	}
	const int submitRc = dcn_dal_dmub_submit_batch(&pkt, 1u, 5000u, nullptr);
	if (submitRc != DCN41_OK) {
		RDNA4LOG("rdna4scan: fams2 flip submit failed mc=%#llx rc=%d",
		         static_cast<unsigned long long>(targetMc), submitRc);
		return false;
	}
	return true;
}

void scan_write_vrr_vtotal_locked(uint32_t otg, uint32_t prevReg, uint32_t targetReg) {
	if (!gDcn.armed || otg >= rdna4vrr::kMaxOtgInstances || targetReg == 0u) return;
	rdna4modeset::Hw hw {};
	hw.cookie = &gDcn;
	hw.rdSeg = [](void *c, uint32_t segIdx, uint32_t off) -> uint32_t {
		auto *d = static_cast<DcnState *>(c);
		if (!d || segIdx >= DCN41_NUM_SEGS) return 0xFFFFFFFFu;
		return dcn_rreg(d, d->seg[segIdx] + off);
	};
	hw.wrSeg = [](void *c, uint32_t segIdx, uint32_t off, uint32_t val) -> bool {
		auto *d = static_cast<DcnState *>(c);
		if (!d || segIdx >= DCN41_NUM_SEGS) return false;
		dcn_wreg(d, d->seg[segIdx] + off, val);
		return true;
	};
	hw.delayUs = &dcn_udelay;
	(void)rdna4vrr::updateVrrFixedTargetVTotal(hw, otg, prevReg, targetReg);
}

void scan_restore_vrr_nominal_locked() {
	if (!gScan.vrrPacer.configured || !gScan.vrrPacerRegDirty || !gDcn.armed ||
	    !rdna4displaytxn::held()) {
		return;
	}
	const uint32_t nomLines = gScan.vrrPacer.cfg.nominalVTotal
	                              ? gScan.vrrPacer.cfg.nominalVTotal
	                              : gScan.vrrPacer.cfg.vTotalMin;
	const uint32_t nomReg = (nomLines >= 2u)
	                            ? ((nomLines - 1u) & rdna4vrr::kOtgVTotalRegMask)
	                            : 0u;
	if (nomReg != 0u) {
		const uint32_t prevReg = gScan.vrrPacerAppliedReg ? gScan.vrrPacerAppliedReg : nomReg;
		gDcn.tag = "vrrrest";
		scan_write_vrr_vtotal_locked(gScan.vrrPacer.cfg.otg, prevReg, nomReg);
		gScan.vrrPacerAppliedReg = nomReg;
	}
	gScan.vrrPacerRegDirty = false;
}

} // namespace

IOLock *scan_lock() {
	if (gScan.lock == nullptr) {
		IOLock *fresh = IOLockAlloc();
		if (fresh != nullptr && !OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void *volatile *>(&gScan.lock))) {
			IOLockFree(fresh);
		}
	}
	return gScan.lock;
}

static void scan_read_geom_pipe(uint32_t hubp, ScanGeom *geomOut) {
	const uint32_t vpDim = dcn_rreg(&gDcn, hubp_reg(kOffViewportDim, hubp));
	const uint32_t pitchReg = dcn_rreg(&gDcn, hubp_reg(kOffSurfPitch, hubp));
	const uint32_t surfCfg = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, hubp));
	const uint32_t cnvcPix = dcn_rreg(&gDcn, cnvc_pix_fmt_reg(hubp));
	const uint32_t tileCfg = dcn_rreg(&gDcn, hubp_reg(kOffTilingConfig, hubp));
	const uint32_t surfCtl = dcn_rreg(&gDcn, hubp_reg(kOffSurfControl, hubp));

	const uint32_t agreedFmt = rdna4scan::resolve_pipe_plane_format(surfCfg, cnvcPix);
	if (agreedFmt == 0u && surfCfg != UINT32_MAX && cnvcPix != UINT32_MAX &&
	    (surfCfg & 0x7Fu) != (cnvcPix & 0x17Fu) && hubp < DCN41_NUM_PIPES) {
		const uint32_t bit = 1u << hubp;
		if ((__atomic_fetch_or(&gPipeFmtMismatchLogged, bit, __ATOMIC_RELAXED) & bit) == 0u) {
			RDNA4LOG("rdna4scan: HUBP%u/CNVC%u format mismatch hubp=%#x cnvc=%#x (fail-closed)",
			         hubp, hubp, surfCfg & 0x7Fu, cnvcPix & 0x17Fu);
		}
	}

	geomOut->w = vpDim & 0xFFFFu;
	geomOut->h = (vpDim >> 16) & 0xFFFFu;
	geomOut->pitchPx = (pitchReg & 0xFFFFu) + 1u;
	geomOut->fmt = agreedFmt;
	geomOut->sw = (tileCfg == UINT32_MAX) ? UINT32_MAX : (tileCfg & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK);
	const uint32_t dccMask = DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK |
	                         DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__SECONDARY_SURFACE_DCC_EN_MASK;
	geomOut->dcc = (surfCtl & dccMask) != 0u;
}

void scan_read_geom(ScanGeom *geomOut) {
	scan_read_geom_pipe(gScan.hubp, geomOut);
}

// Read-only latch poll called under gScan.lock (never acks IRQs).
static bool scan_poll_locked(bool byIrq) {
	uint32_t hwFrame = 0u;
	const uint64_t extFrame = (dcn41_otg_get_frame_count(&gDcn.d, gScan.otg, &hwFrame) == DCN41_OK)
	                              ? rdna4scan::fc_extend(gScan.fc, hwFrame)
	                              : gScan.fc.v;
	if (!gScan.tbl.pendActive) {
		return false;
	}
	const uint32_t flipCtl = dcn_rreg(&gDcn, hubp_reg(kOffFlipControl, gScan.hubp));
	if (flipCtl == 0xFFFFFFFFu) {
		return false;
	}
	const bool stillPending = (flipCtl & 0x100u) != 0u;
	if (!rdna4scan::latch_observe(gScan.tbl, stillPending, extFrame)) {
		return false;
	}
	const uint64_t ts = now_ns();
	if (gScan.firstLatchNs == 0ULL) {
		gScan.firstLatchNs = ts;
	}
	gScan.lastLatchNs = ts;
	if (byIrq) {
		gScan.latchIrq += 1ULL;
	} else {
		gScan.latchPoll += 1ULL;
	}
	return true;
}

// The interrupt path handles active scanout VUPDATE_NO_LOCK events without sleeping.
bool scanIrq(const struct dcn41_irq &irq, uint64_t nowNs, int *ar) {
	if (irq.kind == DCN41_IRQ_VSTARTUP || irq.kind == DCN41_IRQ_HPD || irq.kind == DCN41_IRQ_HPD_RX) {
		return false;
	}
	IOLock *mtx = gScan.lock;
	if (mtx == nullptr) {
		return false;
	}
	IOLockLock(mtx);
	if (!gScan.acquired) {
		IOLockUnlock(mtx);
		return false;
	}

	gDcn.tag = "irqack";
	*ar = dcn41_irq_ack(&gDcn.d, irq);

	if (rdna4scan::storm_note(gScan.storm, nowNs)) {
		struct dcn41_irq disableSrc { gDcn.srcKind, gDcn.srcInst };
		gDcn.tag = "stormoff";
		(void)dcn41_irq_set(&gDcn.d, disableSrc, false);
		gDcn.srcEnabled = false;
		gDcn.stormTripped = true;
		if (disableSrc.kind == DCN41_IRQ_VUPDATE_NO_LOCK && disableSrc.inst == gDcn.primaryVblOtg) {
			__atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
			__atomic_store_n(&gDcn.primaryVblStorm.tripped, true, __ATOMIC_RELEASE);
		}
		gScan.stormTrips += 1ULL;
		gScan.wantRestore = true;
		gScan.wantWhy = "IRQ storm guard (rate)";
		RDNA4LOG("rdna4scan: storm guard tripped (>%u DCE IRQs in %llu ms); disabled source and queued restore",
		         rdna4scan::kStormLimit,
		         static_cast<unsigned long long>(rdna4scan::kStormWindowNs / 1000000ULL));
	}

	if (irq.kind == DCN41_IRQ_VUPDATE_NO_LOCK && irq.inst == gScan.otg) {
		gScan.vupdates += 1ULL;
		if (gScan.vrrPacer.configured && gScan.otg == gScan.vrrPacer.cfg.otg) {
			rdna4vrrpace::observe_vbl(gScan.vrrPacer, nowNs);
		}
		if (!gScan.restoring && !scan_poll_locked(true)) {
			rdna4scan::note_vupdate_no_latch(gScan.tbl);
		}
	}

	IOLockUnlock(mtx);
	return true;
}

static uint32_t scan_restore(const char *why, bool force, uint32_t expectGen, uint64_t *out,
                             uint32_t expectOwnerSessionId = 0u, bool modeChange = false) {
	using namespace rdna4scan;
	IOLock *mtx = gScan.lock;
	if (mtx == nullptr) {
		if (out) {
			out[0] = 1ULL;
			out[1] = 0ULL;
		}
		return 0u;
	}
	IOLockLock(mtx);
	if (expectGen != 0u && gScan.gen != expectGen) {
		IOLockUnlock(mtx);
		if (out) {
			out[0] = 1ULL;
			out[1] = 0ULL;
		}
		return 0u;
	}
	if (gScan.acquired && !scan_session_authorized(gScan.ownerSessionId, expectOwnerSessionId)) {
		IOLockUnlock(mtx);
		if (out) {
			out[0] = 0ULL;
			out[1] = 0ULL;
		}
		return kNotPermitted;
	}
	const uint32_t otgIdx = gScan.otg;
	const uint32_t hubpIdx = gScan.hubp;
	if (gScan.restoring) {
		for (uint32_t waitMs = 0u; waitMs < 2000u && gScan.restoring; ++waitMs) {
			IOLockUnlock(mtx);
			IOSleep(1);
			IOLockLock(mtx);
		}
		uint64_t curMc = 0ULL;
		const bool ok = !gScan.restoring && !gScan.restoreFailed && gDcn.armed &&
		                (dcn41_hubp_require_linear(&gDcn.d, hubpIdx) == DCN41_OK) &&
		                (dcn41_hubp_read_primary_addr(&gDcn.d, hubpIdx, &curMc) == DCN41_OK) &&
		                (curMc == gScan.consoleMc);
		if (modeChange && ok && !gScan.acquired && !gScan.restoreFailed &&
		    !gScan.storm.tripped && !gScan.wantRestore && gScan.wdRestores == 0ULL) {
			gScan.modeChangeRelease = true;
		}
		IOLockUnlock(mtx);
		if (out) {
			out[0] = ok ? 1ULL : 0ULL;
			out[1] = curMc;
		}
		return 0u;
	}

	uint64_t livePrimary = 0ULL;
	const bool primaryReadable = gDcn.armed && (dcn41_hubp_read_primary_addr(&gDcn.d, hubpIdx, &livePrimary) == DCN41_OK);
	const bool mustRestore = gScan.acquired || (force && gScan.haveConsole && primaryReadable && livePrimary != gScan.consoleMc);
	if (!mustRestore) {
		scan_restore_vrr_nominal_locked();
		const bool alreadyClean = !gScan.haveConsole ||
		                          (primaryReadable && livePrimary == gScan.consoleMc &&
		                           dcn41_hubp_require_linear(&gDcn.d, hubpIdx) == DCN41_OK);
		if (gScan.haveConsole && primaryReadable) {
			gScan.restoreFailed = !alreadyClean;
		}
		if (modeChange && !gScan.acquired && !gScan.restoreFailed &&
		    !gScan.storm.tripped && !gScan.wantRestore && gScan.wdRestores == 0ULL) {
			gScan.modeChangeRelease = true;
		}
		IOLockUnlock(mtx);
		if (out) {
			out[0] = alreadyClean ? 1ULL : 0ULL;
			out[1] = primaryReadable ? livePrimary : 0ULL;
		}
		return 0u;
	}

	gScan.restoring = true;
	gScan.modeChangeRestoring = modeChange && (gScan.wdRestores == 0ULL);
	const uint64_t savedConsoleMc = gScan.consoleMc;
	// Clear frozen boot-console VRAM offscreen BEFORE flipping HUBP0 back to savedConsoleMc
	// so modeset / idle / release restores never flash a stale historical progress bar frame.
	if (gScan.haveConsole && gScan.consoleBytes != 0ULL && gDcn.dev != nullptr &&
	    gDcn.dev->bar0 != nullptr && savedConsoleMc >= gDcn.dev->vramMcBase) {
		const uint64_t off = savedConsoleMc - gDcn.dev->vramMcBase;
		if (off < gDcn.dev->bar0Size && gScan.consoleBytes <= gDcn.dev->bar0Size - off) {
			amdgpu::bar0_memset_vram(*gDcn.dev, off, 0u, static_cast<size_t>(gScan.consoleBytes));
			amdgpu::amdgpu_hdp_flush(*gDcn.dev);
		}
	}
	const uint64_t startNs = now_ns();
	const uint64_t sessPresents = gScan.tbl.presents;
	const uint64_t sessLatched = gScan.tbl.latched;
	const uint64_t sessReplaced = gScan.tbl.replaced;
	const uint64_t sessRepeats = gScan.tbl.repeats;

	bool fams2Failed = false;
	bool queueDmubFlip = false;

	RestoreSm sm {};
	restore_begin(sm, savedConsoleMc);
	RestoreAct step = restore_next(sm, false, 0ULL, 0ULL, true);
	while (step != kActDone) {
		if (step == kActProgram) {
			if (dcn41_hubp_require_linear(&gDcn.d, hubpIdx) != DCN41_OK) break;
			gDcn.tag = "scanback";
			const int flipRc = dcn41_hubp_program_flip(&gDcn.d, hubpIdx, savedConsoleMc, 0u, false, false);
			if (flipRc != DCN41_OK) {
				RDNA4LOG("rdna4scan: restore attempt %u flip to %#llx failed rc=%d",
				         sm.attempts, static_cast<unsigned long long>(savedConsoleMc), flipRc);
			} else {
				queueDmubFlip = true;
			}
			step = kActPoll;
			continue;
		}
		const uint32_t pipeIdx = gScan.otg;
		IOLockUnlock(mtx);
		if (queueDmubFlip) {
			queueDmubFlip = false;
			if (!scan_fams2_passthrough_flip(pipeIdx, savedConsoleMc)) {
				fams2Failed = true;
			}
		}
		IOSleep(1);
		IOLockLock(mtx);

		bool hwPend = true;
		uint64_t hwEarly = 0ULL;
		uint64_t hwPrimary = 0ULL;
		const bool readOk = (dcn41_hubp_is_flip_pending(&gDcn.d, hubpIdx, &hwPend, &hwEarly) == DCN41_OK) &&
		                    (dcn41_hubp_read_primary_addr(&gDcn.d, hubpIdx, &hwPrimary) == DCN41_OK);
		step = restore_next(sm, readOk, hwPrimary, hwEarly, hwPend);
	}

	bool finalPend = true;
	uint64_t finalEarly = 0ULL;
	uint64_t finalPrimary = 0ULL;
	const bool finalRead = (dcn41_hubp_is_flip_pending(&gDcn.d, hubpIdx, &finalPend, &finalEarly) == DCN41_OK) &&
	                       (dcn41_hubp_read_primary_addr(&gDcn.d, hubpIdx, &finalPrimary) == DCN41_OK);
	if (fams2Failed) {
		__atomic_store_n(&gScanFams2FaultPending, 1u, __ATOMIC_RELEASE);
	}
	const bool verified = !fams2Failed && finalRead &&
	                      restore_verified(finalPrimary, finalEarly, finalPend, savedConsoleMc) &&
	                      (dcn41_hubp_require_linear(&gDcn.d, hubpIdx) == DCN41_OK);

	if (gDcn.srcEnabled && gDcn.srcKind == static_cast<uint8_t>(DCN41_IRQ_VUPDATE_NO_LOCK) && gDcn.srcInst == otgIdx) {
		const bool fbStillNeedsIrq = __atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) &&
		                             (gDcn.primaryVblOtg == otgIdx);
		if (!fbStillNeedsIrq) {
			struct dcn41_irq disableSrc { gDcn.srcKind, gDcn.srcInst };
			gDcn.tag = "scanirqoff";
			(void)dcn41_irq_set(&gDcn.d, disableSrc, false);
		}
		gDcn.srcEnabled = false;
	}

	scan_restore_vrr_nominal_locked();
	table_init(gScan.tbl, savedConsoleMc, gScan.consoleBytes);
	const bool priorWantRestore = gScan.wantRestore;
	gScan.acquired = false;
	gScan.ownerSessionId = 0u;
	gScan.modeChangeRelease = modeChange && verified && !gScan.storm.tripped &&
	                          !priorWantRestore && (gScan.wdRestores == 0ULL);
	gScan.modeChangeRestoring = false;
	gScan.wantRestore = false;
	gScan.wantWhy = nullptr;
	gScan.restores += 1ULL;
	if (!verified) {
		gScan.restoreFailures += 1ULL;
	}
	gScan.restoreFailed = !verified;
	__atomic_store_n(&gScan.active, 0u, __ATOMIC_RELEASE);
	gScan.restoring = false;

	RDNA4LOG("rdna4scan: restore (%s) otg=%u hubp=%u console=%#llx primary=%#llx earliest=%#llx pend=%d -> %s (attempts=%u, %llu us) "
	         "session=[presents=%llu latched=%llu replaced=%llu repeats=%llu]",
	         why ? why : "?", otgIdx, hubpIdx, static_cast<unsigned long long>(savedConsoleMc),
	         static_cast<unsigned long long>(finalPrimary), static_cast<unsigned long long>(finalEarly),
	         finalPend ? 1 : 0, verified ? "VERIFIED" : "UNVERIFIED", sm.attempts,
	         static_cast<unsigned long long>((now_ns() - startNs) / 1000ULL),
	         static_cast<unsigned long long>(sessPresents), static_cast<unsigned long long>(sessLatched),
	         static_cast<unsigned long long>(sessReplaced), static_cast<unsigned long long>(sessRepeats));

	IOLockUnlock(mtx);
	if (out) {
		out[0] = verified ? 1ULL : 0ULL;
		out[1] = finalPrimary;
	}
	return 0u;
}

static void scan_watchdog_loop(uint32_t targetGen) {
	uint32_t leaseSkips = 0u;
	uint64_t prevVupdates = 0ULL;
	bool sawVupdateSample = false;

	for (;;) {
		IOSleep(50);
		rdna4_display_fast_txn fastTxn(false);
		if (!fastTxn.ok) {
			if (!scanActive()) {
				break;
			}
			if (leaseSkips++ < 8u) {
				RDNA4LOG("rdna4scan: watchdog deferred due to display lease contention");
			}
			continue;
		}

		IOLock *mtx = gScan.lock;
		if (mtx == nullptr) {
			break;
		}
		IOLockLock(mtx);
		if (!gScan.acquired || gScan.gen != targetGen) {
			IOLockUnlock(mtx);
			break;
		}
		if (gScan.restoring) {
			IOLockUnlock(mtx);
			continue;
		}

		const bool vupdateStalled = sawVupdateSample && (gScan.vupdates == prevVupdates);
		prevVupdates = gScan.vupdates;
		sawVupdateSample = true;

		(void)scan_poll_locked(false);
		ScanGeom live {};
		scan_read_geom(&live);
		const bool geomChanged =
			(rdna4scan::geom_check(live.w, live.h, live.pitchPx, live.fmt, live.sw, live.dcc) != rdna4scan::kGeomOk) ||
			(live.w != gScan.width) || (live.h != gScan.height) ||
			(live.pitchPx != gScan.pitchPx) || (live.fmt != gScan.fmt);

		const char *restoreReason = nullptr;
		if (gScan.wantRestore) {
			restoreReason = gScan.wantWhy ? gScan.wantWhy : "requested";
		} else if (geomChanged) {
			restoreReason = "live plane geometry changed";
		} else if (rdna4scan::idle_expired(now_ns(), gScan.lastActivityNs)) {
			restoreReason = "idle watchdog: 5 s without scanout activity";
		}

		recoverVupdateAckUnderTxn(gScan.otg, vupdateStalled);
		IOLockUnlock(mtx);

		if (restoreReason != nullptr) {
			fastTxn.release();
			rdna4_display_txn exclTxn(rdna4peer::kLeaseLocalDisplay);
			if (!exclTxn.ok) {
				if (!scanActive()) {
					break;
				}
				continue;
			}
			IOLockLock(mtx);
			const bool stillOwned = gScan.acquired && (gScan.gen == targetGen) && !gScan.restoring;
			if (stillOwned) {
				gScan.wdRestores += 1ULL;
			}
			IOLockUnlock(mtx);
			if (!stillOwned) {
				exclTxn.release();
				break;
			}
			RDNA4LOG("rdna4scan: watchdog triggering console restore: %s", restoreReason);
			(void)scan_restore(restoreReason, false, targetGen, nullptr);
			exclTxn.release();
			if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
				garnet_primary_fb_disarm_fams2_for_fault();
			}
			break;
		}
	}
}

static void scan_watchdog(void *arg, wait_result_t) {
	scan_watchdog_loop(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg)));
	__atomic_fetch_sub(&gScan.watchdogAlive, 1u, __ATOMIC_RELEASE);
}

uint32_t scanGeneration() { return gScan.gen; }

bool scanActive() {
	return __atomic_load_n(&gScan.active, __ATOMIC_SEQ_CST) != 0u;
}

static volatile uint32_t gDisplayTransitionCount = 0u;

void displayTransitionBegin() {
	__atomic_fetch_add(&gDisplayTransitionCount, 1u, __ATOMIC_SEQ_CST);
}

void displayTransitionEnd() {
	__atomic_fetch_sub(&gDisplayTransitionCount, 1u, __ATOMIC_SEQ_CST);
}

bool displayTransitionBusy() {
	return __atomic_load_n(&gDisplayTransitionCount, __ATOMIC_SEQ_CST) != 0u;
}

uint32_t planeFormatForOtg(uint32_t otg) {
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || otg >= DCN41_NUM_PIPES) {
		return 0u;
	}
	uint32_t pipes[4] {};
	const uint32_t nPipes = resolve_hubps_for_otg(otg, pipes);
	if (nPipes == 0u) {
		return 0u;
	}
	uint32_t surfCfgs[4] {};
	uint32_t cnvcPixs[4] {};
	for (uint32_t i = 0u; i < nPipes; ++i) {
		surfCfgs[i] = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, pipes[i]));
		cnvcPixs[i] = dcn_rreg(&gDcn, cnvc_pix_fmt_reg(pipes[i]));
	}
	const uint32_t agreedFmt = rdna4scan::resolve_otg_plane_format(surfCfgs, cnvcPixs, nPipes);
	if (agreedFmt == 0u) {
		const uint32_t bit = 1u << otg;
		if ((__atomic_fetch_or(&gOtgFmtMismatchLogged, bit, __ATOMIC_RELAXED) & bit) == 0u) {
			RDNA4LOG("rdna4scan: OTG%u plane format mismatch across %u pipe(s) p0=%u hubp=%#x cnvc=%#x (fail-closed)",
			         otg, nPipes, pipes[0], surfCfgs[0] & 0x7Fu, cnvcPixs[0] & 0x17Fu);
		}
	}
	return agreedFmt;
}

uint32_t primaryPlaneFormat() {
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
		return 0u;
	}
	uint32_t otg = garnet_primary_fb_active_otg();
	if (otg >= DCN41_NUM_PIPES) {
		const int lit = lit_otg();
		if (lit < 0 || lit >= static_cast<int>(DCN41_NUM_PIPES)) {
			return 0u;
		}
		otg = static_cast<uint32_t>(lit);
	}
	return planeFormatForOtg(otg);
}

namespace {

volatile uint32_t gDispVramFlipOwned = 0u;

bool program_hubp_pitch_if_needed(uint32_t hubp, uint32_t pitchPx, bool *outChanged) {
	if (pitchPx == 0u || pitchPx > 16384u) return true;
	const uint32_t pitchReg = hubp_reg(kOffSurfPitch, hubp);
	const uint32_t curPitch = dcn_rreg(&gDcn, pitchReg);
	if (curPitch == UINT32_MAX) return false;
	const uint32_t wantPitch = (pitchPx - 1u) & 0x3FFFu;
	if ((curPitch & 0x3FFFu) != wantPitch) {
		const uint64_t refBefore = gDcn.allow.refused;
		gDcn.tag = "disppitch";
		dcn_wreg(&gDcn, pitchReg, (curPitch & ~0x3FFFu) | wantPitch);
		if (gDcn.allow.refused != refBefore) return false;
		if (outChanged) *outChanged = true;
	}
	return true;
}

bool pipe_needs_format_update(uint32_t hubp, uint32_t targetCnvcFmt, bool swapRb) {
	if (targetCnvcFmt != 8u && targetCnvcFmt != 10u && targetCnvcFmt != 25u) return false;
	const uint32_t wantHubpFmt = (targetCnvcFmt == 25u) ? 24u : targetCnvcFmt;
	const uint32_t wantBar = swapRb ? kHubpRetAbgrBar : kHubpRetArgbBar;
	const uint32_t surfCfg = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, hubp));
	const uint32_t cnvcPix = dcn_rreg(&gDcn, cnvc_pix_fmt_reg(hubp));
	const uint32_t retCtl  = dcn_rreg(&gDcn, hubp_reg(kOffHubpRetControl, hubp));
	if (surfCfg == UINT32_MAX || cnvcPix == UINT32_MAX || retCtl == UINT32_MAX) return true;
	return ((surfCfg & 0x7Fu) != wantHubpFmt) ||
	       ((cnvcPix & 0x17Fu) != targetCnvcFmt) ||
	       ((retCtl & kHubpRetCbCrMask) != wantBar);
}

// Program HUBP + HUBPRET crossbar + CNVC pixel format + FCNV bias/scale for
// ARGB8888 (8), ARGB/ABGR2101010 (10), or ABGR16161616F (HUBP=24 + crossbar + CNVC=25).
// Caller must hold SURFACE_UPDATE_LOCK or OTG_MASTER_UPDATE_LOCK.
bool program_pipe_pixel_format_locked(uint32_t hubp, uint32_t targetCnvcFmt,
                                      bool swapRb, bool *outFmtChanged) {
	if (targetCnvcFmt == 0u) return true;
	if (targetCnvcFmt != 8u && targetCnvcFmt != 10u && targetCnvcFmt != 25u) return false;
	const uint32_t wantHubpFmt = (targetCnvcFmt == 25u) ? 24u : targetCnvcFmt;
	const uint32_t wantBar = swapRb ? kHubpRetAbgrBar : kHubpRetArgbBar;

	const uint32_t retReg  = hubp_reg(kOffHubpRetControl, hubp);
	const uint32_t cfgReg  = hubp_reg(kOffSurfConfig, hubp);
	const uint32_t pixReg  = cnvc_pix_fmt_reg(hubp);
	const uint32_t ctlReg  = cnvc_reg(kSeg2Cnvc0FmtCntl, hubp);

	const uint32_t curRet = dcn_rreg(&gDcn, retReg);
	const uint32_t curCfg = dcn_rreg(&gDcn, cfgReg);
	const uint32_t curPix = dcn_rreg(&gDcn, pixReg);
	const uint32_t curCtl = dcn_rreg(&gDcn, ctlReg);
	if (curRet == UINT32_MAX || curCfg == UINT32_MAX ||
	    curPix == UINT32_MAX || curCtl == UINT32_MAX) {
		return false;
	}

	const bool changed = ((curCfg & 0x7Fu) != wantHubpFmt) ||
	                     ((curPix & 0x17Fu) != targetCnvcFmt) ||
	                     ((curRet & kHubpRetCbCrMask) != wantBar);
	if (!changed) return true;

	const uint64_t refBefore = gDcn.allow.refused;
	gDcn.tag = "dispfmt";
	dcn_wreg(&gDcn, retReg, (curRet & ~kHubpRetCbCrMask) | wantBar);
	dcn_wreg(&gDcn, cfgReg, (curCfg & ~0x7Fu) | wantHubpFmt);
	dcn_wreg(&gDcn, pixReg, (curPix & ~0x17Fu) | targetCnvcFmt);
	dcn_wreg(&gDcn, ctlReg, kCnvcFmtCntlStandard);
	if (targetCnvcFmt == 10u) {
		dcn_wreg(&gDcn, cnvc_reg(kSeg2Cnvc0Alpha2Bit, hubp), kCnvcAlpha2BitDefault);
	}
	// Match DCN 4.01 dpp35_program_bias_and_scale_fcnv defaults (bias=0, scale=1.0 FP19).
	for (uint32_t ch = 0u; ch < 3u; ++ch) {
		dcn_wreg(&gDcn, cnvc_reg(kSeg2Cnvc0FcnvBiasR + ch, hubp), 0u);
		dcn_wreg(&gDcn, cnvc_reg(kSeg2Cnvc0FcnvScaleR + ch, hubp), kCnvcFcnvScaleOne);
	}
	if (gDcn.allow.refused != refBefore) return false;
	if (outFmtChanged) *outFmtChanged = true;
	return true;
}

bool program_single_hubp_flip_atomic(uint32_t hubp, uint64_t targetMc,
                                     uint32_t pitchPx, uint32_t targetCnvcFmt,
                                     bool swapRb, bool *outPitchChanged,
                                     bool *outFmtChanged, bool otgAlreadyLocked) {
	const uint32_t flipReg = hubp_reg(kOffFlipControl, hubp);
	bool lockApplied = false;
	if (!otgAlreadyLocked) {
		const uint32_t flipBefore = dcn_rreg(&gDcn, flipReg);
		lockApplied = (flipBefore != UINT32_MAX) &&
		              ((flipBefore & DCN41_HUBPREQ_DCSURF_FLIP_CONTROL__SURFACE_UPDATE_LOCK_MASK) == 0u);
		if (lockApplied) {
			gDcn.tag = "dispfliplk";
			dcn_wreg(&gDcn, flipReg,
			         flipBefore | DCN41_HUBPREQ_DCSURF_FLIP_CONTROL__SURFACE_UPDATE_LOCK_MASK);
		}
	}
	bool fmtOk = program_pipe_pixel_format_locked(hubp, targetCnvcFmt, swapRb, outFmtChanged);
	bool pitchOk = fmtOk && program_hubp_pitch_if_needed(hubp, pitchPx, outPitchChanged);
	gDcn.tag = "dispflip";
	const int flipRc = pitchOk ? dcn41_hubp_program_flip(&gDcn.d, hubp, targetMc, 0u, false, false)
	                           : DCN41_E_HW;
	if (lockApplied) {
		const uint32_t flipAfter = dcn_rreg(&gDcn, flipReg);
		if (flipAfter != UINT32_MAX) {
			dcn_wreg(&gDcn, flipReg,
			         flipAfter & ~DCN41_HUBPREQ_DCSURF_FLIP_CONTROL__SURFACE_UPDATE_LOCK_MASK);
		}
	}
	return pitchOk && (flipRc == DCN41_OK);
}

} // namespace

void dispSetVramFlipOwned(bool owned) {
	__atomic_store_n(&gDispVramFlipOwned, owned ? 1u : 0u, __ATOMIC_RELEASE);
}

bool dispQueryPipeHw(uint32_t dispIdx, DispPipeHwInfo *out) {
	if (!out) return false;
	*out = DispPipeHwInfo {};
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || gDcn.d.magic != DCN41_DEV_MAGIC) {
		return false;
	}

	SecondaryPlaneInfo sec {};
	if (dispIdx != 0u) {
		if (!querySecondaryPlane(dispIdx, &sec) || !sec.active || sec.blanked ||
		    sec.pipe >= DCN41_NUM_PIPES || sec.otg >= DCN41_NUM_PIPES) {
			return false;
		}
	}

	uint64_t fallbackPriMc = 0ull, fallbackPriBytes = 0ull;
	uint32_t fallbackPriPitchPx = 0u;
	if (dispIdx == 0u) {
		uint64_t conOff = 0ull, conLen = 0ull;
		uint32_t conRow = 0u;
		if (rdna4_console_region(&conOff, &conLen, nullptr, nullptr, &conRow) &&
		    gDcn.dev != nullptr && gDcn.dev->vramMcBase != 0ull) {
			fallbackPriMc = gDcn.dev->vramMcBase + conOff;
			fallbackPriBytes = conLen;
			if (conRow >= 4u && (conRow % 4u) == 0u) {
				fallbackPriPitchPx = conRow / 4u;
			}
		}
	}

	IOLock *mtx = scan_lock();
	if (!mtx) return false;
	IOLockLock(mtx);

	out->scanoutLo = gDcn.d.scanout_lo;
	out->scanoutHi = gDcn.d.scanout_hi;
	if (dispIdx == 0u) {
		out->scanOwned = gScan.acquired || gScan.restoring;
		out->transitionBusy = displayTransitionBusy();
		uint32_t otg = garnet_primary_fb_active_otg();
		if (otg >= DCN41_NUM_PIPES) {
			const int lit = lit_otg();
			if (lit >= 0 && lit < static_cast<int>(DCN41_NUM_PIPES)) {
				otg = static_cast<uint32_t>(lit);
			}
		}
		if (otg < DCN41_NUM_PIPES) {
			out->otg = otg;
			out->nHubps = resolve_hubps_for_otg(otg, out->hubps);
			if (out->nHubps > 0u) {
				uint32_t totalW = 0u;
				bool okGeom = true;
				ScanGeom g0 {};
				for (uint32_t i = 0u; i < out->nHubps; ++i) {
					ScanGeom gi {};
					scan_read_geom_pipe(out->hubps[i], &gi);
					if (i == 0u) g0 = gi;
					if (gi.w == 0u || gi.h == 0u || gi.fmt == 0u ||
					    gi.h != g0.h || gi.pitchPx != g0.pitchPx || gi.fmt != g0.fmt ||
					    gi.sw != 0u || gi.dcc) {
						okGeom = false;
						break;
					}
					totalW += gi.w;
				}
				if (okGeom) {
					out->width   = totalW;
					out->height  = g0.h;
					out->pitchPx = g0.pitchPx;
					out->fmt     = g0.fmt;
					out->fallbackFmt = (g0.fmt == 25u) ? 10u : g0.fmt;
					out->sw      = g0.sw;
					out->dcc     = g0.dcc;
					(void)dcn41_hubp_read_primary_addr(&gDcn.d, out->hubps[0], &out->currentMc);
					out->fallbackMc      = gScan.haveConsole ? gScan.consoleMc : fallbackPriMc;
					out->fallbackBytes   = gScan.haveConsole ? gScan.consoleBytes : fallbackPriBytes;
					out->fallbackPitchPx = fallbackPriPitchPx ? fallbackPriPitchPx : g0.pitchPx;
					out->ready = (out->width != 0u && out->height != 0u && out->fmt != 0u);
				}
			}
		}
	} else {
		out->otg = sec.otg;
		out->nHubps = 1u;
		out->hubps[0] = sec.pipe;
		ScanGeom g {};
		scan_read_geom_pipe(sec.pipe, &g);
		out->width   = g.w;
		out->height  = g.h;
		out->pitchPx = g.pitchPx;
		out->fmt     = g.fmt;
		out->fallbackFmt = (sec.planeDepth == 1) ? 10u : 8u;
		out->sw      = g.sw;
		out->dcc     = g.dcc;
		(void)dcn41_hubp_read_primary_addr(&gDcn.d, sec.pipe, &out->currentMc);
		out->fallbackMc      = sec.mcA;
		out->fallbackBytes   = sec.frameBytes;
		out->fallbackPitchPx = (sec.pitchBytes >= 4u && (sec.pitchBytes % 4u) == 0u)
		                           ? (sec.pitchBytes / 4u)
		                           : g.pitchPx;
		out->ready = (g.w != 0u && g.h != 0u && g.fmt != 0u && g.sw == 0u && !g.dcc);
	}

	IOLockUnlock(mtx);
	if (out->ready && out->otg < DCN41_NUM_PIPES) {
		bool hdr10On = false;
		if (garnet::dcn::sharedDisplayGammaController().getHdr10Flags(out->otg, &hdr10On, nullptr)) {
			out->hdr10Active = hdr10On;
		}
		out->fp16DmlReady = (dispQueryPipeBppDml(dispIdx) == 8u);
		out->vblArmed = (dispIdx == 0u) ? garnet_primary_fb_vbl_armed()
		                                : GarnetDisplayNub::vblArmedForIndex(dispIdx);
	}
	return out->ready;
}

bool dispProgramFlip(uint32_t dispIdx, uint32_t otg, const uint32_t *hubps,
                     uint32_t nHubps, uint64_t targetMc, bool isPrimary,
                     uint32_t pitchPx, bool isRestore,
                     uint32_t targetCnvcFmt, bool swapRb, bool hdr10Fp16) {
	if (!hubps || nHubps == 0u || nHubps > 4u || otg >= DCN41_NUM_PIPES || targetMc == 0ull) {
		return false;
	}
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || gDcn.d.magic != DCN41_DEV_MAGIC) {
		return false;
	}
	// Restore callers (modeset/DPMS/scanAcquire preemption) may already hold the
	// calling thread's display lease; only acquire a fast lease when none is held.
	uint64_t leaseTok = 0ull;
	bool acquiredFast = false;
	if (!(isRestore && rdna4displaytxn::held()) &&
	    !rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
		if (!rdna4displaytxn::begin_fast(false, &leaseTok, 0u)) {
			return false;
		}
		acquiredFast = true;
	}
	auto releaseFastLease = [&]() {
		if (acquiredFast && leaseTok != 0ull) {
			rdna4displaytxn::end(leaseTok);
			leaseTok = 0ull;
			acquiredFast = false;
		}
	};

	// Determine outside gScan.lock whether HDR10 linear-FP16 OGAM/CSC needs a bank flip.
	const bool wantHdr10Fp16 = (!isRestore && hdr10Fp16);
	bool curHdr10Fp16 = false;
	bool curHdr10Active = false;
	(void)garnet::dcn::sharedDisplayGammaController().getHdr10Flags(otg, &curHdr10Active, &curHdr10Fp16);
	const bool hdr10Fp16Transition = (wantHdr10Fp16 && curHdr10Active && !curHdr10Fp16) ||
	                                 (!wantHdr10Fp16 && curHdr10Fp16);
	bool fmtWillChange = false;
	if (targetCnvcFmt != 0u) {
		for (uint32_t i = 0u; i < nHubps; ++i) {
			if (pipe_needs_format_update(hubps[i], targetCnvcFmt, swapRb)) {
				fmtWillChange = true;
				break;
			}
		}
	}

	// Lock OTG_MASTER_UPDATE_LOCK outside gScan.lock whenever switching HDR10 FP16 PQ
	// or format/multi-pipe ODM so HUBP, CNVC, CM_POST_CSC, and MPCC_OGAM latch on the same VUPDATE.
	const bool useOtgLock = (nHubps > 1u) || fmtWillChange || hdr10Fp16Transition;
	bool lockedOtg = false;
	if (useOtgLock) {
		lockedOtg = (dcn41_otg_lock(&gDcn.d, otg) == DCN41_OK);
		if (!lockedOtg && (fmtWillChange || hdr10Fp16Transition)) {
			releaseFastLease();
			return false;
		}
	}
	if (hdr10Fp16Transition) {
		const dcn41_gamma_status_t gs =
		    garnet::dcn::sharedDisplayGammaController().setHdr10Fp16Mode(
		        hubps, nHubps, wantHdr10Fp16, DCN41_HDR_GAMUT_P3_TO_BT2020);
		if (wantHdr10Fp16 && gs != DCN41_GAMMA_OK) {
			if (lockedOtg) (void)dcn41_otg_unlock(&gDcn.d, otg);
			releaseFastLease();
			return false;
		}
	}

	IOLock *mtx = scan_lock();
	if (!mtx) {
		if (lockedOtg) (void)dcn41_otg_unlock(&gDcn.d, otg);
		releaseFastLease();
		return false;
	}
	IOLockLock(mtx);

	bool ok = false;
	bool pitchChanged = false;
	bool fmtChanged = false;
	const uint32_t prevOwned = __atomic_load_n(&gDispVramFlipOwned, __ATOMIC_ACQUIRE);
	bool setOwnedHere = false;
	do {
		if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) break;
		if (isPrimary && (gScan.acquired || gScan.restoring)) break;
		if (!isRestore && isPrimary && displayTransitionBusy()) break;
		if (isPrimary && dispIdx == 0u) {
			if (isRestore) {
				// Console/modeset/preemption restore releases DisplayPipe flip ownership
				// under gScan.lock so scanAcquire never sees a stale ownership bit.
				__atomic_store_n(&gDispVramFlipOwned, 0u, __ATOMIC_RELEASE);
			} else {
				// Claim ownership under gScan.lock BEFORE programming HUBP so scanAcquire sees it.
				__atomic_store_n(&gDispVramFlipOwned, 1u, __ATOMIC_RELEASE);
				setOwnedHere = true;
			}
		}
		if (nHubps == 1u) {
			if (dcn41_hubp_require_linear(&gDcn.d, hubps[0]) != DCN41_OK) break;
			ok = program_single_hubp_flip_atomic(
			    hubps[0], targetMc, pitchPx, targetCnvcFmt, swapRb,
			    &pitchChanged, &fmtChanged, lockedOtg);
		} else {
			bool linOk = true;
			for (uint32_t i = 0u; i < nHubps; ++i) {
				if (dcn41_hubp_require_linear(&gDcn.d, hubps[i]) != DCN41_OK) {
					linOk = false;
					break;
				}
			}
			if (!linOk) break;
			ok = true;
			for (uint32_t i = 0u; i < nHubps; ++i) {
				if (!program_pipe_pixel_format_locked(hubps[i], targetCnvcFmt, swapRb, &fmtChanged)) {
					ok = false;
				}
				if (ok && !program_hubp_pitch_if_needed(hubps[i], pitchPx, &pitchChanged)) {
					ok = false;
				}
				if (ok && dcn41_hubp_program_flip(&gDcn.d, hubps[i], targetMc, 0u, false, false) != DCN41_OK) {
					ok = false;
				}
			}
		}
	} while (false);
	if (!ok && setOwnedHere) {
		__atomic_store_n(&gDispVramFlipOwned, prevOwned, __ATOMIC_RELEASE);
	}

	IOLockUnlock(mtx);
	if (lockedOtg) {
		(void)dcn41_otg_unlock(&gDcn.d, otg);
	}

	bool fams2Disarm = false;
	if (!isRestore && ok && isPrimary && dispIdx == 0u) {
		if ((pitchChanged || fmtChanged) && dcn_fams2_flip_route() != 0u) {
			// Primary pitch or BPP/format diverged from DML-solved FAMS2 parameters; disarm outside locks.
			fams2Disarm = true;
		} else if (nHubps == 1u) {
			fams2Disarm = !scan_fams2_passthrough_flip(otg, targetMc);
			recoverVupdateAckUnderTxn(otg, false);
		}
	}
	releaseFastLease();
	if (fams2Disarm) {
		__atomic_store_n(&gScanFams2FaultPending, 1u, __ATOMIC_RELEASE);
		if (!rdna4displaytxn::held()) {
			clear_pending_fams2_fault();
		}
	}
	return ok;
}

bool dispPollFlipStatus(uint32_t hubp, uint64_t expectedMc,
                        bool *outLatched, uint64_t *outEarliestMc) {
	if (outLatched) *outLatched = false;
	if (outEarliestMc) *outEarliestMc = 0ull;
	if (hubp >= DCN41_NUM_PIPES || !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
		return false;
	}
	IOLock *mtx = scan_lock();
	if (!mtx) return false;
	IOLockLock(mtx);

	bool hwPend = true;
	uint64_t earliestMc = 0ull;
	const int rc = dcn41_hubp_is_flip_pending(&gDcn.d, hubp, &hwPend, &earliestMc);
	IOLockUnlock(mtx);

	if (rc != DCN41_OK && rc != DCN41_E_NOREQ) {
		return false;
	}
	if (outEarliestMc) *outEarliestMc = earliestMc;
	if (outLatched) *outLatched = (!hwPend && earliestMc == expectedMc);
	return true;
}

namespace {
struct VblCache {
	uint64_t atNs;
	uint64_t periodNs;
	uint32_t otg;
	uint32_t hTot;
	uint32_t vTot;
	uint32_t valid;
};

struct VblCacheTable {
	VblCache pipes[DCN41_NUM_PIPES];
	uint32_t primaryOtg;
	uint32_t primaryValid;
};

VblCacheTable gVbl {};
constexpr uint64_t kVblCacheNs = 250ULL * 1000000ULL;

bool vbl_refresh_otg(uint32_t pipeIdx, uint64_t nowNs, uint64_t fallbackPixClkHz) {
	if (pipeIdx >= DCN41_NUM_PIPES) {
		return false;
	}
	VblCache &slot = gVbl.pipes[pipeIdx];
	slot.valid = 0u;
	struct dcn41_dev *hw = &gLr.d;
	bool enabled = false;
	uint32_t actW = 0u;
	uint32_t actH = 0u;
	if (dcn41_otg_get_active_size(hw, pipeIdx, &enabled, &actW, &actH) != DCN41_OK || !enabled) {
		return false;
	}
	uint32_t hTotM1 = 0u;
	uint32_t vTotM1 = 0u;
	if (dcn41_otg_get_totals(hw, pipeIdx, &hTotM1, &vTotM1) != DCN41_OK) {
		return false;
	}
	const uint32_t hTotal = hTotM1 + 1u;
	const uint32_t vTotal = vTotM1 + 1u;

	uint64_t pixClkHz = 0ULL;
	if (!rdna4lr_dp_clock(&gLr, pipeIdx, &pixClkHz)) {
		if (fallbackPixClkHz != 0ULL) {
			pixClkHz = fallbackPixClkHz;
		} else {
			uint32_t ha = 0u, va = 0u, ht = 0u, vt = 0u, hf = 0u, hs = 0u, vf = 0u, vs = 0u;
			uint64_t liveClk = 0ULL;
			if (rdna4lr_live(&gLr, &ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &liveClk) != 0u &&
			    ht == hTotal && vt == vTotal) {
				pixClkHz = liveClk;
			}
		}
	}
	if (!rdna4lr_raster_matches(&gLr, pipeIdx, actW, actH, hTotal, vTotal)) {
		return false;
	}
	const uint64_t period = rdna4disp::vbl_period_ns(hTotal, vTotal, pixClkHz);
	if (period == 0ULL) {
		return false;
	}
	slot.otg = pipeIdx;
	slot.hTot = hTotal;
	slot.vTot = vTotal;
	slot.periodNs = period;
	slot.atNs = nowNs;
	slot.valid = 1u;
	return true;
}

bool vbl_refresh(uint64_t nowNs) {
	gVbl.primaryValid = 0u;
	struct dcn41_dev *hw = &gLr.d;
	for (uint32_t idx = 0u; idx < DCN41_NUM_PIPES; ++idx) {
		bool enabled = false;
		uint32_t w = 0u;
		uint32_t h = 0u;
		if (dcn41_otg_get_active_size(hw, idx, &enabled, &w, &h) != DCN41_OK) {
			return false;
		}
		if (enabled) {
			if (!vbl_refresh_otg(idx, nowNs, 0ULL)) {
				return false;
			}
			gVbl.primaryOtg = idx;
			gVbl.primaryValid = 1u;
			return true;
		}
	}
	return false;
}

bool vbl_sample_otg_internal(uint32_t pipeIdx,
                             uint64_t fallbackPixClkHz,
                             uint64_t *periodNs,
                             uint64_t *delayNs,
                             uint64_t *nowAbs) {
	if (pipeIdx >= DCN41_NUM_PIPES || !periodNs || !delayNs || !nowAbs || gLr.state != RDNA4LR_READY) {
		return false;
	}
	VblCache &slot = gVbl.pipes[pipeIdx];
	const uint64_t curNs = now_ns();
	const bool stale = !slot.valid || (curNs < slot.atNs) || ((curNs - slot.atNs) > kVblCacheNs);
	if (stale && !vbl_refresh_otg(pipeIdx, curNs, fallbackPixClkHz)) {
		return false;
	}

	uint32_t vbs = 0u;
	uint32_t vbe = 0u;
	uint32_t hPos = 0u;
	uint32_t vPos = 0u;
	const uint64_t sampleAbs = mach_absolute_time();
	if (dcn41_otg_get_scanoutpos(&gLr.d, slot.otg, &vbs, &vbe, &hPos, &vPos) != DCN41_OK) {
		return false;
	}
	uint64_t computedDelay = 0ULL;
	if (!rdna4disp::vbl_delay_ns(vPos, hPos, vbs, slot.hTot, slot.vTot, slot.periodNs, &computedDelay)) {
		slot.valid = 0u;
		return false;
	}
	*periodNs = slot.periodNs;
	*delayNs = computedDelay;
	*nowAbs = sampleAbs;
	return true;
}
}  // namespace

bool vblSample(uint64_t *periodNs, uint64_t *delayNs, uint64_t *nowAbs) {
	if (!periodNs || !delayNs || !nowAbs || gLr.state != RDNA4LR_READY) {
		return false;
	}
	const uint64_t curNs = now_ns();
	const bool priStale = !gVbl.primaryValid || gVbl.primaryOtg >= DCN41_NUM_PIPES ||
	                      !gVbl.pipes[gVbl.primaryOtg].valid ||
	                      (curNs < gVbl.pipes[gVbl.primaryOtg].atNs) ||
	                      ((curNs - gVbl.pipes[gVbl.primaryOtg].atNs) > kVblCacheNs);
	if (priStale && !vbl_refresh(curNs)) {
		return false;
	}
	return vbl_sample_otg_internal(gVbl.primaryOtg, 0ULL, periodNs, delayNs, nowAbs);
}

bool vblSampleForOtg(uint32_t otg,
                     uint64_t fallbackPixClkHz,
                     uint64_t *periodNs,
                     uint64_t *delayNs,
                     uint64_t *nowAbs) {
	return vbl_sample_otg_internal(otg, fallbackPixClkHz, periodNs, delayNs, nowAbs);
}

void vblInvalidateOtg(uint32_t otg) {
	if (otg < DCN41_NUM_PIPES) {
		gVbl.pipes[otg].valid = 0u;
		if (gVbl.primaryValid && gVbl.primaryOtg == otg) {
			gVbl.primaryValid = 0u;
		}
	}
}

void scanEscape(const char *reason) {
	if (gScan.lock == nullptr) {
		return;
	}
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		RDNA4LOG("rdna4scan: escape (%s) refused: display lease busy", reason ? reason : "?");
		return;
	}
	(void)scan_restore(reason, true, 0u, nullptr);
	txn.release();
	clear_pending_fams2_fault();
}

void scanEscapeModeChange(const char *reason) {
	if (gScan.lock == nullptr) {
		return;
	}
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		RDNA4LOG("rdna4scan: mode-change escape (%s) refused: display lease busy", reason ? reason : "?");
		return;
	}
	(void)scan_restore(reason, true, 0u, nullptr, 0u, /*modeChange=*/true);
	txn.release();
	if (!rdna4displaytxn::held()) {
		clear_pending_fams2_fault();
	}
}

void scanLogState() {
	if (gScan.acquires == 0ULL) {
		return;
	}
	RDNA4LOG("dcn-state: scanout acq=%llu rst=%llu(fail=%llu) active=%d gen=%u console=%#llx "
	         "pres=%llu lat=%llu repl=%llu rpt=%llu vupd=%llu irq=%llu poll=%llu ref=%llu gref=%llu wd=%llu storm=%llu",
	         static_cast<unsigned long long>(gScan.acquires),
	         static_cast<unsigned long long>(gScan.restores),
	         static_cast<unsigned long long>(gScan.restoreFailures),
	         gScan.acquired ? 1 : 0, gScan.gen,
	         static_cast<unsigned long long>(gScan.consoleMc),
	         static_cast<unsigned long long>(gScan.tbl.presents),
	         static_cast<unsigned long long>(gScan.tbl.latched),
	         static_cast<unsigned long long>(gScan.tbl.replaced),
	         static_cast<unsigned long long>(gScan.tbl.repeats),
	         static_cast<unsigned long long>(gScan.vupdates),
	         static_cast<unsigned long long>(gScan.latchIrq),
	         static_cast<unsigned long long>(gScan.latchPoll),
	         static_cast<unsigned long long>(gScan.refused),
	         static_cast<unsigned long long>(gScan.geomRefused),
	         static_cast<unsigned long long>(gScan.wdRestores),
	         static_cast<unsigned long long>(gScan.stormTrips));
}

uint32_t scanQuery(struct rdna4n_scan_query *o) {
	using namespace rdna4scan;
	if (!gDcn.armed) {
		return kNotReady;
	}
	IOLock *mtx = scan_lock();
	if (mtx == nullptr) {
		return kNoResources;
	}
	IOLockLock(mtx);
	bzero(o, sizeof(*o));

	const int activePipe = lit_otg();
	const uint32_t queryOtg = (activePipe >= 0 && activePipe < static_cast<int>(DCN41_NUM_PIPES))
	                              ? static_cast<uint32_t>(activePipe)
	                              : 0xFFFFFFFFu;
	const uint32_t queryHubp = (queryOtg < DCN41_NUM_PIPES)
	                               ? (gScan.acquired && gScan.otg == queryOtg ? gScan.hubp
	                                                                           : resolve_hubp_for_otg(queryOtg))
	                               : 0xFFFFFFFFu;
	ScanGeom geom {};
	if (queryHubp < DCN41_NUM_PIPES) {
		scan_read_geom_pipe(queryHubp, &geom);
	}

	const bool dpmsBlanked = garnet_primary_fb_dpms_blanked();
	const bool geomOk = (queryOtg < DCN41_NUM_PIPES && queryHubp < DCN41_NUM_PIPES &&
	                     geom_check(geom.w, geom.h, geom.pitchPx, geom.fmt, geom.sw, geom.dcc) == kGeomOk);
	uint32_t qFlags = query_lit_flags(queryOtg < DCN41_NUM_PIPES, dpmsBlanked, geomOk,
	                                  RDNA4N_SCANQ_LIT, RDNA4N_SCANQ_GEOM_OK);
	if (amdgpu::native_s1b_state().gate == rdna4native::kGateOn) {
		qFlags |= RDNA4N_SCANQ_NATIVE;
	}
	if (gScan.acquired) {
		qFlags |= RDNA4N_SCANQ_ACQUIRED;
	}

	struct dcn41_otg_timing rawTiming {};
	struct dcn41_timing_decoded decTiming {};
	if (queryOtg < DCN41_NUM_PIPES && dcn41_otg_read_timing(&gDcn.d, queryOtg, &rawTiming) == DCN41_OK) {
		dcn41_otg_timing_decode(&rawTiming, &decTiming);
		o->h_active = decTiming.h_active;
		o->v_active = decTiming.v_active;
		o->h_total = decTiming.h_total;
		o->v_total = decTiming.v_total;
	}

	uint64_t pixClkHz = 0ULL;
	if (queryOtg < DCN41_NUM_PIPES && rdna4lr_dp_clock(&gLr, queryOtg, &pixClkHz)) {
		qFlags |= RDNA4N_SCANQ_DTO_VALID;
	} else if (queryOtg < DCN41_NUM_PIPES) {
		uint32_t ha = 0u, va = 0u, ht = 0u, vt = 0u, hf = 0u, hs = 0u, vf = 0u, vs = 0u;
		uint64_t fallbackClk = 0ULL;
		if (liveRaster(&ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &fallbackClk) != 0u) {
			pixClkHz = fallbackClk;
		}
	}

	if (queryOtg < DCN41_NUM_PIPES &&
	    !rdna4lr_raster_matches(&gLr, queryOtg,
	                            decTiming.h_active, decTiming.v_active,
	                            decTiming.h_total, decTiming.v_total)) {
		IOLockUnlock(mtx);
		return kNotReady;
	}

	uint32_t hdrNits = 0u;
	if (garnet_primary_fb_hdr_state(&hdrNits)) {
		qFlags |= RDNA4N_SCANQ_HDR10;
		o->hdr_ref_white_nits = hdrNits;
	}

	o->pix_clk_khz = static_cast<uint32_t>(pixClkHz / 1000ULL);
	o->refresh_mhz = static_cast<uint32_t>(refresh_mhz(pixClkHz, decTiming.h_total, decTiming.v_total));
	o->pitch_px = geom.pitchPx;
	o->hubp_format = geom.fmt;
	o->sw_mode = geom.sw;
	o->otg = queryOtg;
	o->dcc_en = geom.dcc ? 1u : 0u;
	o->flags = qFlags;

	uint32_t rawFc = 0u;
	const bool fcOk = (queryOtg < DCN41_NUM_PIPES) &&
	                  (dcn41_otg_get_frame_count(&gDcn.d, queryOtg, &rawFc) == DCN41_OK);
	o->frame_count = gScan.acquired ? (fcOk ? fc_extend(gScan.fc, rawFc) : gScan.fc.v) : static_cast<uint64_t>(rawFc);

	uint64_t primaryMc = 0ULL;
	uint64_t earliestMc = 0ULL;
	bool flipPend = false;
	if (queryHubp < DCN41_NUM_PIPES) {
		(void)dcn41_hubp_read_primary_addr(&gDcn.d, queryHubp, &primaryMc);
		(void)dcn41_hubp_is_flip_pending(&gDcn.d, queryHubp, &flipPend, &earliestMc);
	}

	o->console_mc = gScan.haveConsole ? gScan.consoleMc : primaryMc;
	o->plane_mc = primaryMc;
	o->earliest_mc = earliestMc;
	o->acquired = gScan.acquired ? 1u : 0u;
	o->plane_w = geom.w;
	o->plane_h = geom.h;

	IOLockUnlock(mtx);

	// Check secondary displays outside gScan.lock (querySecondaryPlane takes gSecPlaneLock;
	// displayGeometryForIndex takes leaf gNubLock). Fall back to the online nub snapshot so
	// DUAL_ACTIVE / DUAL_SAME_GEOM stay accurate even during transient plane teardown/modesets.
	const uint32_t priW = geom.w ? geom.w : o->h_active;
	const uint32_t priH = geom.h ? geom.h : o->v_active;
	for (uint32_t idx = 1u; idx <= GARNET_DISP_INDEX_MAX; ++idx) {
		SecondaryPlaneInfo sec {};
		uint32_t secW = 0u, secH = 0u;
		bool secOnline = false;
		if (querySecondaryPlane(idx, &sec) && sec.active) {
			secOnline = true;
			secW = sec.width;
			secH = sec.height;
		} else if (GarnetDisplayNub::displayGeometryForIndex(idx, &secW, &secH)) {
			secOnline = true;
		}
		if (!secOnline) continue;
		o->flags |= RDNA4N_SCANQ_DUAL_ACTIVE;
		if (dual_same_geom(priW, priH, true, secW, secH)) {
			o->flags |= RDNA4N_SCANQ_DUAL_SAME_GEOM;
		}
	}
	return kOk;
}

uint32_t scanAcquire(uint64_t replyOut[2], uint32_t sessionId) {
	using namespace rdna4scan;
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	for (uint32_t attempt = 1u; !txn.ok && attempt < 10u; ++attempt) {
		IODelay(200);
		if (rdna4displaytxn::covers(rdna4peer::kLeaseLocalDisplay, 0u)) {
			txn.ok = true;
			txn.token = 0u;
		} else {
			txn.ok = rdna4displaytxn::begin(rdna4peer::kLeaseLocalDisplay, 0u, &txn.token);
		}
	}
	if (acquire_transition_busy(txn.ok, displayTransitionBusy())) {
		return kBusy;
	}
	if (!gDcn.armed || amdgpu::native_s1b_state().gate != rdna4native::kGateOn ||
	    garnet_primary_fb_dpms_blanked()) {
		return kNotReady;
	}
	IOLock *mtx = scan_lock();
	if (mtx == nullptr) {
		return kNoResources;
	}
	// rdna4scan takes precedence over DisplayPipe VRAM flips: ask DisplayPipe to
	// restore HUBP to the static console address and yield ownership outside gScan.lock.
	for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
		if (__atomic_load_n(&gDispVramFlipOwned, __ATOMIC_ACQUIRE) == 0u) break;
		rdna4disp_on_primary_modeset(true);
	}
	IOLockLock(mtx);

	uint32_t rc = kOk;
	bool enabledIrqHere = false;
	uint32_t armedOtg = 0u;
	do {
		if (gScan.acquired || gScan.restoring ||
		    __atomic_load_n(&gDispVramFlipOwned, __ATOMIC_ACQUIRE) != 0u) {
			rc = kBusy;
			break;
		}
		if (gDcn.srcEnabled) {
			RDNA4LOG("rdna4scan: acquire refused: DCN IRQ already active");
			rc = kBusy;
			break;
		}
		const int activePipe = lit_otg();
		if (activePipe < 0 || activePipe >= static_cast<int>(DCN41_NUM_PIPES)) {
			RDNA4LOG("rdna4scan: acquire refused: no active lit OTG (activePipe=%d)", activePipe);
			rc = kNotReady;
			break;
		}
		const uint32_t otgIdx = static_cast<uint32_t>(activePipe);
		const uint32_t hubpIdx = resolve_hubp_for_otg(otgIdx);
		if (hubpIdx >= DCN41_NUM_PIPES) {
			RDNA4LOG("rdna4scan: acquire refused: OTG%u has no connected HUBP", otgIdx);
			rc = kNotReady;
			break;
		}
		armedOtg = otgIdx;

		ScanGeom geom {};
		scan_read_geom_pipe(hubpIdx, &geom);
		const uint32_t geomErr = geom_check(geom.w, geom.h, geom.pitchPx, geom.fmt, geom.sw, geom.dcc);
		if (geomErr != kGeomOk) {
			RDNA4LOG("rdna4scan: acquire refused: OTG%u/HUBP%u plane %ux%u pitch=%u fmt=%u sw=%u dcc=%d err=%u",
			         otgIdx, hubpIdx, geom.w, geom.h, geom.pitchPx, geom.fmt, geom.sw, geom.dcc ? 1 : 0, geomErr);
			rc = kUnsupported;
			break;
		}

		ConsoleExactProps exact {};
		read_console_exact(hubpIdx, &exact);
		if (!restore_exact(exact.vmid, exact.tmz, exact.flipType, exact.vpStart)) {
			RDNA4LOG("rdna4scan: acquire refused: non-zero restore props vmid=%u tmz=%d flipType=%u vpStart=%#x",
			         exact.vmid, exact.tmz ? 1 : 0, exact.flipType, exact.vpStart);
			rc = kUnsupported;
			break;
		}

		if (gDcn.d.scanout_hi == 0ULL) {
			RDNA4LOG("rdna4scan: acquire refused: scanout aperture unconfigured");
			rc = kNotReady;
			break;
		}

		uint64_t primaryMc = 0ULL;
		if (dcn41_hubp_read_primary_addr(&gDcn.d, hubpIdx, &primaryMc) != DCN41_OK || primaryMc == 0ULL) {
			RDNA4LOG("rdna4scan: acquire refused: HUBP%u primary address unreadable (%#llx)",
			         hubpIdx, static_cast<unsigned long long>(primaryMc));
			rc = kNotReady;
			break;
		}
		if (primaryMc < gDcn.d.scanout_lo || primaryMc >= gDcn.d.scanout_hi) {
			RDNA4LOG("rdna4scan: acquire refused: console %#llx outside scanout aperture",
			         static_cast<unsigned long long>(primaryMc));
			rc = kNotReady;
			break;
		}
		if (gScan.haveConsole && gScan.otg == otgIdx && gScan.hubp == hubpIdx && primaryMc != gScan.consoleMc) {
			RDNA4LOG("rdna4scan: acquire refused: plane=%#llx differs from recorded console=%#llx",
			         static_cast<unsigned long long>(primaryMc), static_cast<unsigned long long>(gScan.consoleMc));
			rc = kBusy;
			break;
		}

		gDcn.d.hubp_request_addr[hubpIdx] = primaryMc;
		gDcn.d.hubp_request_valid[hubpIdx] = 1;
		bool hwPend = true;
		uint64_t hwEarly = 0ULL;
		if (dcn41_hubp_is_flip_pending(&gDcn.d, hubpIdx, &hwPend, &hwEarly) != DCN41_OK || hwPend || hwEarly != primaryMc) {
			RDNA4LOG("rdna4scan: acquire refused: HUBP%u plane busy pend=%d earliest=%#llx primary=%#llx",
			         hubpIdx, hwPend ? 1 : 0, static_cast<unsigned long long>(hwEarly), static_cast<unsigned long long>(primaryMc));
			rc = kBusy;
			break;
		}

		struct dcn41_irq vupdIrq { static_cast<uint8_t>(DCN41_IRQ_VUPDATE_NO_LOCK), static_cast<uint8_t>(otgIdx) };
		gDcn.tag = "scanirq";
		if (dcn41_irq_set(&gDcn.d, vupdIrq, true) != DCN41_OK) {
			RDNA4LOG("rdna4scan: acquire refused: failed to arm OTG%u VUPDATE_NO_LOCK", otgIdx);
			rc = kNotReady;
			break;
		}
		enabledIrqHere = true;
		gDcn.srcEnabled = true;
		gDcn.srcKind = vupdIrq.kind;
		gDcn.srcInst = vupdIrq.inst;
		gDcn.enabledAtNs = now_ns();
		gDcn.entriesAtEnable = gDcn.dceEntries;
		gDcn.stormTripped = false;
		gDcn.firstEntryNs = 0ULL;
		gDcn.lastEntryNs = 0ULL;
		gDcn.logBudget = kDceLogBudget;

		gScan.otg = otgIdx;
		gScan.hubp = hubpIdx;
		gScan.ownerSessionId = sessionId;
		gScan.haveConsole = true;
		gScan.consoleMc = primaryMc;
		gScan.consoleBytes = static_cast<uint64_t>(geom.pitchPx) * 4ULL * geom.h;
		gScan.width = geom.w;
		gScan.height = geom.h;
		gScan.pitchPx = geom.pitchPx;
		gScan.fmt = geom.fmt;
		table_init(gScan.tbl, primaryMc, gScan.consoleBytes);
		gScan.fc = FcExt{ 0ULL, false };
		gScan.storm = Storm{ 0ULL, 0u, false };
		gScan.presentSeq = 0ULL;
		gScan.vupdates = 0ULL;
		gScan.latchIrq = 0ULL;
		gScan.latchPoll = 0ULL;
		gScan.refused = 0ULL;
		gScan.geomRefused = 0ULL;
		gScan.wdRestores = 0ULL;
		gScan.stormTrips = 0ULL;
		gScan.firstLatchNs = 0ULL;
		gScan.lastLatchNs = 0ULL;
		gScan.geomWarned = false;
		gScan.wantRestore = false;
		gScan.wantWhy = nullptr;

		uint32_t rawFc = 0u;
		if (dcn41_otg_get_frame_count(&gDcn.d, otgIdx, &rawFc) == DCN41_OK) {
			(void)fc_extend(gScan.fc, rawFc);
		}
		gScan.lastActivityNs = now_ns();
		gScan.restoreFailed = false;
		gScan.gen += 1u;
		gScan.acquires += 1ULL;
		gScan.acquired = true;
		gScan.modeChangeRelease = false;
		gScan.modeChangeRestoring = false;
		__atomic_store_n(&gScan.active, 1u, __ATOMIC_SEQ_CST);

		thread_t wdThread = nullptr;
		__atomic_fetch_add(&gScan.watchdogAlive, 1u, __ATOMIC_ACQ_REL);
		const kern_return_t kr = kernel_thread_start(&scan_watchdog,
		                                             reinterpret_cast<void *>(static_cast<uintptr_t>(gScan.gen)),
		                                             &wdThread);
		if (kr != KERN_SUCCESS) {
			__atomic_fetch_sub(&gScan.watchdogAlive, 1u, __ATOMIC_ACQ_REL);
			RDNA4LOG("rdna4scan: acquire refused: watchdog spawn failed kr=%#x", kr);
			gScan.acquired = false;
			gScan.ownerSessionId = 0u;
			__atomic_store_n(&gScan.active, 0u, __ATOMIC_RELEASE);
			rc = kNotReady;
			break;
		}
		thread_deallocate(wdThread);
		enabledIrqHere = false;

		replyOut[0] = primaryMc;
		replyOut[1] = gScan.fc.v;
		RDNA4LOG("rdna4scan: acquired gen=%u otg=%u hubp=%u sess=%u plane=%ux%u pitch=%u fmt=%u console=%#llx (%llu B) win=[%#llx,%#llx) fc=%llu",
		         gScan.gen, otgIdx, hubpIdx, sessionId, geom.w, geom.h, geom.pitchPx, geom.fmt,
		         static_cast<unsigned long long>(primaryMc),
		         static_cast<unsigned long long>(gScan.consoleBytes),
		         static_cast<unsigned long long>(gDcn.d.scanout_lo),
		         static_cast<unsigned long long>(gDcn.d.scanout_hi),
		         static_cast<unsigned long long>(gScan.fc.v));
	} while (false);

	if (rc != kOk && enabledIrqHere) {
		struct dcn41_irq disableSrc { static_cast<uint8_t>(DCN41_IRQ_VUPDATE_NO_LOCK), static_cast<uint8_t>(armedOtg) };
		gDcn.tag = "scanirqoff";
		(void)dcn41_irq_set(&gDcn.d, disableSrc, false);
		gDcn.srcEnabled = false;
	}

	IOLockUnlock(mtx);
	return rc;
}

uint32_t scanRegister(bool boVis,
                      uint64_t boMc,
                      uint64_t boSize,
                      uint64_t offset,
                      uint32_t pitchBytes,
                      uint32_t width,
                      uint32_t height,
                      uint32_t format,
                      uint64_t out[2],
                      bool boDcc,
                      uint32_t sessionId) {
	using namespace rdna4scan;
	IOLock *mtx = gScan.lock;
	if (mtx == nullptr) {
		return kNotReady;
	}
	IOLockLock(mtx);

	uint32_t rc = kOk;
	do {
		if (!gScan.acquired || gScan.restoring || gScan.wantRestore) {
			rc = kNotReady;
			break;
		}
		if (!scan_session_authorized(gScan.ownerSessionId, sessionId)) {
			rc = kNotPermitted;
			break;
		}
		gScan.lastActivityNs = now_ns();
		ScanGeom live {};
		scan_read_geom(&live);
		if (geom_check(live.w, live.h, live.pitchPx, live.fmt, live.sw, live.dcc) != kGeomOk ||
		    live.w != gScan.width || live.h != gScan.height ||
		    live.pitchPx != gScan.pitchPx || live.fmt != gScan.fmt) {
			rc = kNotReady;
			break;
		}
		if (width != live.w || format != gScan.fmt) {
			rc = kBadArg;
			break;
		}
		const Fb win { gDcn.d.scanout_lo, gDcn.d.scanout_hi, gScan.consoleMc, gScan.consoleBytes };
		uint64_t slotMc = 0ULL;
		uint64_t slotBytes = 0ULL;
		const BoRef boRef { boVis, boMc, boSize, boDcc };
		rc = reg_bounds(boRef, offset, pitchBytes, height, live.pitchPx * 4u, live.h, win, &slotMc, &slotBytes);
		if (rc != kOk) {
			break;
		}
		uint32_t slotIdx = kNoSlot;
		rc = slot_register(gScan.tbl, slotMc, slotBytes, &slotIdx);
		if (rc != kOk) {
			break;
		}
		out[0] = slotIdx;
		out[1] = slotMc;
		RDNA4LOG("rdna4scan: registered slot=%u mc=%#llx bytes=%llu boOff=%#llx",
		         slotIdx, static_cast<unsigned long long>(slotMc),
		         static_cast<unsigned long long>(slotBytes), static_cast<unsigned long long>(offset));
	} while (false);

	IOLockUnlock(mtx);
	return rc;
}

void vrrPacingConfigure(uint32_t otg,
                        uint32_t minHz,
                        uint32_t maxHz,
                        uint32_t vTotalMin,
                        uint32_t vTotalMax,
                        uint32_t nominalVTotal,
                        uint64_t pixelClockHz,
                        uint64_t hTotal) {
	IOLock *mtx = scan_lock();
	if (mtx == nullptr) return;
	rdna4vrrpace::PacerConfig cfg {};
	cfg.enabled       = true;
	cfg.otg           = otg;
	cfg.minRefreshHz  = minHz;
	cfg.maxRefreshHz  = maxHz;
	cfg.vTotalMin     = vTotalMin;
	cfg.vTotalMax     = vTotalMax;
	cfg.nominalVTotal = nominalVTotal;
	cfg.pixelClockHz  = pixelClockHz;
	cfg.hTotal        = hTotal;
	IOLockLock(mtx);
	(void)rdna4vrrpace::init(gScan.vrrPacer, cfg);
	gScan.lastVrrPlan = rdna4vrrpace::PresentPlan{};
	gScan.vrrPacerRegDirty = false;
	gScan.vrrPacerAppliedReg = (vTotalMin >= 2u)
	                               ? ((vTotalMin - 1u) & rdna4vrr::kOtgVTotalRegMask)
	                               : 0u;
	IOLockUnlock(mtx);
}

void vrrPacingDisable() {
	IOLock *mtx = gScan.lock;
	if (mtx == nullptr) return;
	IOLockLock(mtx);
	scan_restore_vrr_nominal_locked();
	rdna4vrrpace::reset(gScan.vrrPacer);
	gScan.lastVrrPlan = rdna4vrrpace::PresentPlan{};
	gScan.vrrPacerRegDirty = false;
	gScan.vrrPacerAppliedReg = 0u;
	IOLockUnlock(mtx);
}

void vrrPacingObserveVbl(uint32_t otg, uint64_t nowNs) {
	IOLock *mtx = gScan.lock;
	if (mtx == nullptr) return;
	IOLockLock(mtx);
	if (gScan.vrrPacer.configured && otg == gScan.vrrPacer.cfg.otg) {
		rdna4vrrpace::observe_vbl(gScan.vrrPacer, nowNs);
	}
	IOLockUnlock(mtx);
}

uint32_t scanPresent(uint64_t slotIn, uint64_t flags, uint64_t out[3], uint32_t sessionId) {
	return scanPresentAt(slotIn, flags, 0ULL, out, sessionId);
}

uint32_t scanPresentAt(uint64_t slotIn, uint64_t flags, uint64_t targetPresentNs, uint64_t out[3], uint32_t sessionId) {
	using namespace rdna4scan;
	rdna4_display_fast_txn fastTxn(false);
	if (!fastTxn.ok) {
		return kBusy;
	}
	if (flags != 0ULL || slotIn >= kMaxSlots) {
		return kBadArg;
	}
	IOLock *mtx = gScan.lock;
	if (mtx == nullptr) {
		return kNotReady;
	}
	IOLockLock(mtx);

	uint32_t rc = kOk;
	uint64_t targetMc = 0ULL;
	do {
		if (!gScan.acquired) {
			rc = kNotReady;
			break;
		}
		if (!scan_session_authorized(gScan.ownerSessionId, sessionId)) {
			gScan.refused += 1ULL;
			rc = kNotPermitted;
			break;
		}
		if (gScan.restoring || gScan.wantRestore) {
			gScan.refused += 1ULL;
			rc = kNotReady;
			break;
		}
		const uint64_t presentNowNs = now_ns();
		gScan.lastActivityNs = presentNowNs;
		ScanGeom live {};
		scan_read_geom(&live);
		if (geom_check(live.w, live.h, live.pitchPx, live.fmt, live.sw, live.dcc) != kGeomOk ||
		    live.w != gScan.width || live.h != gScan.height ||
		    live.pitchPx != gScan.pitchPx || live.fmt != gScan.fmt) {
			gScan.geomRefused += 1ULL;
			gScan.refused += 1ULL;
			if (!gScan.geomWarned) {
				gScan.geomWarned = true;
				RDNA4LOG("rdna4scan: present refused: live geometry drifted (%ux%u pitch=%u fmt=%u sw=%u dcc=%d)",
				         live.w, live.h, live.pitchPx, live.fmt, live.sw, live.dcc ? 1 : 0);
			}
			rc = kNotReady;
			break;
		}

		(void)scan_poll_locked(false);
		if (!gScan.tbl.s[slotIn].used) {
			rc = kNotFound;
			break;
		}

		uint64_t plane = 0, early = 0; bool pend = true;
		const bool planeOk = (dcn41_hubp_read_primary_addr(&gDcn.d, gScan.hubp, &plane) == DCN41_OK);
		const bool earlyOk = (dcn41_hubp_is_flip_pending(&gDcn.d, gScan.hubp, &pend, &early) == DCN41_OK);
		if (!present_target_reusable(gScan.tbl, static_cast<uint32_t>(slotIn), plane, early, planeOk, earlyOk)) {
			gScan.refused += 1ULL;
			rc = (planeOk && earlyOk) ? kBusy : kNotReady;
			if (gScan.refused <= 8ULL || (gScan.refused & 255ULL) == 0ULL) {
				RDNA4LOG("rdna4scan: present reuse blocked slot=%llu mc=%#llx plane=%#llx early=%#llx front=%u pend=%u hwPend=%d ok=%d/%d ref=%llu",
				         static_cast<unsigned long long>(slotIn),
				         static_cast<unsigned long long>(gScan.tbl.s[slotIn].mc),
				         static_cast<unsigned long long>(plane),
				         static_cast<unsigned long long>(early),
				         gScan.tbl.front,
				         gScan.tbl.pendActive ? gScan.tbl.pendSlot : kNoSlot,
				         pend ? 1 : 0, planeOk ? 1 : 0, earlyOk ? 1 : 0,
				         static_cast<unsigned long long>(gScan.refused));
			}
			break;
		}
		if (gScan.tbl.pendActive) {
			gScan.refused += 1ULL;
			rc = kBusy;
			break;
		}

		const Table saved = gScan.tbl;
		uint32_t hwFc = 0u;
		const uint64_t extFc = (dcn41_otg_get_frame_count(&gDcn.d, gScan.otg, &hwFc) == DCN41_OK)
		                           ? fc_extend(gScan.fc, hwFc)
		                           : gScan.fc.v;
		const uint64_t nextId = gScan.presentSeq + 1ULL;
		const uint64_t targetFrame = extFc + 1ULL;
		const uint64_t mcAddr = present_begin(gScan.tbl, static_cast<uint32_t>(slotIn), nextId, targetFrame);
		if (mcAddr == 0ULL || !flip_target_ok(gScan.tbl, mcAddr)) {
			gScan.tbl = saved;
			gScan.refused += 1ULL;
			rc = kBadArg;
			break;
		}
		if (gScan.vrrPacer.configured && gScan.otg == gScan.vrrPacer.cfg.otg && gDcn.armed) {
			if (rdna4vrrpace::should_drive_vrr_for_present(targetPresentNs)) {
				const rdna4vrrpace::PresentPlan plan =
				    rdna4vrrpace::schedule_present(gScan.vrrPacer, presentNowNs, targetPresentNs);
				gScan.lastVrrPlan = plan;
				if (plan.valid && !plan.hysteresisHeld) {
					const uint32_t nomLines = gScan.vrrPacer.cfg.nominalVTotal
					                              ? gScan.vrrPacer.cfg.nominalVTotal
					                              : gScan.vrrPacer.cfg.vTotalMin;
					const uint32_t nomReg = (nomLines >= 2u)
					                            ? ((nomLines - 1u) & rdna4vrr::kOtgVTotalRegMask)
					                            : 0u;
					const uint32_t tgtReg = plan.targetVTotalReg & rdna4vrr::kOtgVTotalRegMask;
					const uint32_t prevReg = gScan.vrrPacerAppliedReg ? gScan.vrrPacerAppliedReg : nomReg;
					if (tgtReg != 0u && tgtReg != prevReg) {
						gDcn.tag = "vrrpace";
						scan_write_vrr_vtotal_locked(gScan.otg, prevReg, tgtReg);
						gScan.vrrPacerAppliedReg = tgtReg;
						gScan.vrrPacerRegDirty = (tgtReg != nomReg);
					}
				}
			} else {
				scan_restore_vrr_nominal_locked();
				rdna4vrrpace::reset_to_nominal(gScan.vrrPacer);
				gScan.lastVrrPlan = {};
			}
		}
		gDcn.tag = "scanflip";
		const int flipRc = dcn41_hubp_program_flip(&gDcn.d, gScan.hubp, mcAddr, 0u, false, false);
		if (flipRc != DCN41_OK) {
			gScan.tbl = saved;
			gScan.refused += 1ULL;
			RDNA4LOG("rdna4scan: flip program rejected slot=%llu rc=%d",
			         static_cast<unsigned long long>(slotIn), flipRc);
			rc = kNotReady;
			break;
		}

		targetMc = mcAddr;
		gScan.presentSeq = nextId;
		out[0] = nextId;
		out[1] = targetFrame;
		out[2] = gScan.vupdates;
	} while (false);

	bool fams2Disarm = false;
	const uint32_t pipeIdx = gScan.otg;
	if (rc == kOk && targetMc != 0ULL) {
		IOLockUnlock(mtx);
		fams2Disarm = !scan_fams2_passthrough_flip(pipeIdx, targetMc);
		IOLockLock(mtx);
	}
	recoverVupdateAckUnderTxn(pipeIdx, false);
	IOLockUnlock(mtx);
	fastTxn.release();
	if (fams2Disarm) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
	return rc;
}

uint32_t scanStatus(struct rdna4n_scan_status *o) {
	using namespace rdna4scan;
	IOLock *mtx = gScan.lock;
	if (mtx == nullptr || !gDcn.armed) {
		return kNotReady;
	}
	IOLockLock(mtx);
	bzero(o, sizeof(*o));

	if (gScan.acquired && !gScan.restoring) {
		gScan.lastActivityNs = now_ns();
		(void)scan_poll_locked(false);
	}

	uint64_t plane = 0ULL;
	uint64_t early = 0ULL;
	bool hwPend = false;
	const bool earlyOk = (dcn41_hubp_is_flip_pending(&gDcn.d, gScan.hubp, &hwPend, &early) == DCN41_OK);
	const bool planeOk = dcn41_hubp_read_primary_addr(&gDcn.d, gScan.hubp, &plane) == DCN41_OK;

	uint32_t rawFc = 0u;
	const bool fcOk = (dcn41_otg_get_frame_count(&gDcn.d, gScan.otg, &rawFc) == DCN41_OK);

	auto &rep = *o;
	const auto &tbl = gScan.tbl;
	const StatusReport stRep = status_report_state(
		gScan.acquired,
		gScan.restoring,
		gScan.modeChangeRestoring,
		gScan.modeChangeRelease,
		gScan.storm.tripped,
		gScan.wantRestore,
		RDNA4N_SCANST_RESTORING,
		RDNA4N_SCANST_STORM,
		RDNA4N_SCANST_WANT_RESTORE,
		RDNA4N_SCANST_MODE_CHANGE);
	rep.acquired = stRep.acquired;
	rep.flags = stRep.flags;

	rep.front_slot = tbl.front;
	rep.pending_slot = tbl.pendActive ? tbl.pendSlot : kNoSlot;
	rep.frame_count = gScan.acquired ? (fcOk ? fc_extend(gScan.fc, rawFc) : gScan.fc.v) : static_cast<uint64_t>(rawFc);
	rep.console_mc = gScan.haveConsole ? gScan.consoleMc : plane;
	rep.plane_mc = plane;
	rep.earliest_mc = early;
	rep.presents = tbl.presents;
	rep.latched = tbl.latched;
	rep.replaced = tbl.replaced;
	rep.repeats = tbl.repeats;
	rep.vupdates = gScan.vupdates;
	rep.latch_irq = gScan.latchIrq;
	rep.latch_poll = gScan.latchPoll;
	rep.refused = gScan.refused;
	rep.first_latch_ns = gScan.firstLatchNs;
	rep.last_latch_ns = gScan.lastLatchNs;
	const uint64_t curNs = now_ns();
	rep.idle_ms = (gScan.acquired && curNs >= gScan.lastActivityNs)
	                  ? ((curNs - gScan.lastActivityNs) / 1000000ULL)
	                  : 0ULL;
	rep.watchdog_restores = gScan.wdRestores;
	rep.storm_trips = gScan.stormTrips;
	rep.geom_refused = gScan.geomRefused;

	for (uint32_t i = 0u; i < kMaxSlots; ++i) {
		const Slot &s = gScan.tbl.s[i];
		rdna4n_scan_slot &dst = o->slot[i];
		dst.mc = s.mc;
		dst.latched_frame = s.latchedFrame;
		dst.used = s.used ? 1u : 0u;
		dst.presents = s.presents;
		dst.latches = s.latches;
		if (!s.used) {
			continue;
		}
		uint32_t sf = 0u;
		if (gScan.tbl.pendActive && gScan.tbl.pendSlot == i) sf |= RDNA4N_SCANSLOT_PENDING;
		if (((earlyOk && early == s.mc) || (planeOk && plane == s.mc))) sf |= RDNA4N_SCANSLOT_INUSE;
		if (present_target_reusable(gScan.tbl, i, plane, early, planeOk, earlyOk)) sf |= RDNA4N_SCANSLOT_REUSABLE;
		dst.flags = sf;
	}

	IOLockUnlock(mtx);
	return kOk;
}

uint32_t scanRelease(const char *reason, uint64_t replyOut[2], uint32_t sessionId) {
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		if (replyOut) {
			replyOut[0] = 0ULL;
			replyOut[1] = 0ULL;
		}
		return rdna4scan::kBusy;
	}
	const uint32_t rc = scan_restore(reason, false, 0u, replyOut, sessionId);
	txn.release();
	clear_pending_fams2_fault();
	return rc;
}

// Fail-closed check for an active SubVP phantom pipe referencing any slot in pinMask.
static bool scan_subvp_phantom_busy_with(uint32_t pinMask) {
	const uint32_t routeBits = dcn_fams2_flip_route();
	if ((routeBits & 0x80000000u) == 0u) {
		return false;
	}
	const uint32_t phantomPipe = (routeBits >> 16) & 0xFFu;
	if (phantomPipe >= DCN41_NUM_PIPES) {
		return false;
	}
	if (!gDcn.armed) {
		return true;
	}
	const uint32_t otgOff = DCN41_OTG_OTG_CONTROL(phantomPipe);
	const uint32_t hubpOff = DCN41_HUBP_DCHUBP_CNTL(phantomPipe);
	if (otgOff == DCN41_BAD_OFFSET || hubpOff == DCN41_BAD_OFFSET) {
		return true;
	}
	const uint32_t otgCtl = dcn_rreg(&gDcn, gDcn.seg[2] + otgOff);
	const uint32_t hubpCtl = dcn_rreg(&gDcn, gDcn.seg[2] + hubpOff);
	if (otgCtl == UINT32_MAX || hubpCtl == UINT32_MAX) {
		return true;
	}
	constexpr uint32_t kOtgLitMask = DCN41_OTG_OTG_CONTROL__OTG_MASTER_EN_MASK | (1u << 16);
	const bool pipeActive = (otgCtl & kOtgLitMask) != 0u;
	const bool planeBlanked = (hubpCtl & DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) != 0u;
	if (!pipeActive && planeBlanked) {
		return false;
	}
	uint64_t phantomMc = 0ULL;
	if (dcn41_hubp_read_primary_addr(&gDcn.d, phantomPipe, &phantomMc) != DCN41_OK) {
		return true;
	}
	for (uint32_t idx = 0u; idx < rdna4scan::kMaxSlots; ++idx) {
		if (((pinMask >> idx) & 1u) != 0u && gScan.tbl.s[idx].used && gScan.tbl.s[idx].mc == phantomMc) {
			return true;
		}
	}
	return false;
}

uint32_t scanBoGone(uint32_t pinMask, uint32_t pinGen, bool alwaysFull, uint64_t *out) {
	using namespace rdna4scan;
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		if (out) {
			out[0] = 0ULL;
			out[1] = 0ULL;
		}
		return 2u;
	}
	IOLock *mtx = gScan.lock;
	if (mtx == nullptr) {
		return 0u;
	}
	IOLockLock(mtx);

	bool needFullRestore = false;
	uint32_t statusRc = 0u;
	if (!gScan.acquired && gScan.gen == pinGen && gScan.restoreFailed) {
		statusRc = 2u;
	}
	if (gScan.acquired && gScan.gen == pinGen) {
		uint64_t earliestMc = 0ULL;
		bool hwPend = false;
		const bool earliestOk = !gScan.restoring &&
		                        (dcn41_hubp_is_flip_pending(&gDcn.d, gScan.hubp, &hwPend, &earliestMc) == DCN41_OK);
		const bool forceFull = alwaysFull || gScan.restoring ||
		                       (!alwaysFull && pinMask != 0u && scan_subvp_phantom_busy_with(pinMask));
		const UnpinPlan plan = unpin_plan(gScan.tbl, static_cast<uint8_t>(pinMask), forceFull, earliestMc, earliestOk);
		needFullRestore = plan.fullRelease;
		if (!needFullRestore) {
			for (uint32_t idx = 0u; idx < kMaxSlots; ++idx) {
				if (((plan.dropMask >> idx) & 1u) == 0u) {
					continue;
				}
				(void)slot_unregister(gScan.tbl, idx, earliestMc, earliestOk);
				RDNA4LOG("rdna4scan: unregistered idle slot=%u on BO release", idx);
			}
		}
	}

	IOLockUnlock(mtx);
	if (!needFullRestore) {
		return statusRc;
	}

	uint64_t res[2] = { 1ULL, 0ULL };
	(void)scan_restore("BO hosting scanout slot released", false, pinGen, res);
	txn.release();
	if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
	if (out) {
		out[0] = res[0];
		out[1] = res[1];
	}
	return (res[0] != 0ULL) ? 1u : 2u;
}

bool modeTrialBusy() { return false; }

static void scan_shutdown_under_txn() {
	if (gScan.lock != nullptr) {
		uint64_t res[2] = { 1ULL, 0ULL };
		(void)scan_restore("kext stop", true, 0u, res);
	}
	for (uint32_t ms = 0u; ms < 2000u && __atomic_load_n(&gScan.watchdogAlive, __ATOMIC_ACQUIRE) != 0u; ++ms) {
		IOSleep(1);
	}
	if (__atomic_load_n(&gScan.watchdogAlive, __ATOMIC_ACQUIRE) != 0u) {
		RDNA4LOG("rdna4scan: kext stop: watchdog still active after 2 s");
	}
}

void scanQuiesceForShutdown() {
	// Fence scan_watchdog_loop without taking a display lease or touching HUBP MMIO
	// so S5/restart teardown cannot block on lease contention or race PCI quiesce.
	if (IOLock *mtx = gScan.lock) {
		IOLockLock(mtx);
		gScan.acquired = false;
		gScan.restoring = false;
		gScan.wantRestore = false;
		++gScan.gen;
		IOLockUnlock(mtx);
	}
	for (uint32_t ms = 0u; ms < 500u && __atomic_load_n(&gScan.watchdogAlive, __ATOMIC_ACQUIRE) != 0u; ++ms) {
		IOSleep(1);
	}
}

void scanShutdown() {
	if (rdna4displaytxn::held()) {
		scan_shutdown_under_txn();
		return;
	}
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		RDNA4LOG("scanShutdown refused: display lease busy");
		return;
	}
	scan_shutdown_under_txn();
}

}  // namespace rdna4dcn
