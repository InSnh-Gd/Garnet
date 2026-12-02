#include "dcn_internal.hpp"
#include "dcn41_fams2_pure.h"
#include "dcn41_regs.h"
#include "GarnetPrimaryFramebuffer.hpp"

namespace rdna4dcn {

// ---- build 0.0.603: native scanout (S2a). The plane is taken only while a native RDNA4N client holds it ------------------------------
//
// WHAT THIS WRITES: HUBP0's flip registers through dcn41_hubp_program_flip (the sequence proven at, addresses confined to
// the console and the registered slots by rdna4scan::flip_target_ok on top of dcn41's window), and the VUPDATE_NO_LOCK enable/ack bits of the
// lit OTG through dcn41_irq_set / dcn41_irq_ack (the allowlist gates all of it). Nothing else.
//
// THE CONSOLE IS RESTORED BY ONE FUNCTION, scanRestore, shared by: ScanoutRelease, the RDNA4N close / clientDied / stop path, a BoFree of a
// buffer the hardware is showing, `dcnflip 0` (scanEscape), and the watchdog thread (5 s idle, a rate-guard trip requested from the IRQ
// handler). It programs the console address, waits for the latch by POLLING (no interrupt needed), verifies, and only then drops the state.
//
// LOCKS: see ScanState. Every function here that takes gScan.lock does register I/O only under it; the waits are outside it.
IOLock *scan_lock() {
	if (gScan.lock == nullptr) {
		IOLock *l = IOLockAlloc();
		if (l != nullptr && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gScan.lock)) IOLockFree(l);
	}
	return gScan.lock;
}

// HUBP0's plane geometry, read from the hardware (5 register reads). Caller holds the lock or is single-threaded.
void scan_read_geom(ScanGeom *g) {
	const uint32_t dim   = dcn_rreg(&gDcn, hubp_reg(kOffViewportDim,  0u));
	const uint32_t pitch = dcn_rreg(&gDcn, hubp_reg(kOffSurfPitch,    0u));
	const uint32_t cfg   = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig,   0u));
	const uint32_t tile  = dcn_rreg(&gDcn, hubp_reg(kOffTilingConfig, 0u));
	const uint32_t ctl   = dcn_rreg(&gDcn, hubp_reg(kOffSurfControl,  0u));
	g->w = dim & 0xFFFFu; g->h = (dim >> 16) & 0xFFFFu;
	g->pitchPx = (pitch & 0xFFFFu) + 1u;        /* hubp401 writes surface_pitch - 1 */
	g->fmt = cfg & 0x7Fu;
	g->sw = tile == UINT32_MAX ? UINT32_MAX : tile & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK;
	g->dcc = (ctl & (DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK |
	                 DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__SECONDARY_SURFACE_DCC_EN_MASK)) != 0u;
}

// The four fields that make the restore exact (rdna4scan::restore_exact). Acquire only.
struct ScanExact { uint32_t vmid; bool tmz; uint32_t flipType; uint32_t vpStart; };
static void scan_read_exact(ScanExact *x) {
	x->vmid     = dcn_rreg(&gDcn, hubp_reg(kOffVmidSettings, 0u)) & 0xFu;                 /* HUBPREQ0_VMID_SETTINGS_0.VMID */
	x->tmz      = (dcn_rreg(&gDcn, hubp_reg(kOffSurfControl, 0u)) & 0x1u) != 0u;          /* DCSURF_SURFACE_CONTROL.PRIMARY_SURFACE_TMZ */
	x->flipType = (dcn_rreg(&gDcn, hubp_reg(kOffFlipControl, 0u)) >> 1) & 0x1u;           /* DCSURF_FLIP_CONTROL.SURFACE_FLIP_TYPE */
	x->vpStart  = dcn_rreg(&gDcn, hubp_reg(kOffViewportStart, 0u));                       /* HUBP0_DCSURF_PRI_VIEWPORT_START (x and y) */
}

// One observation of HUBP0: resolves a pending Present into a latch. Caller holds gScan.lock. The latch is the RAW DCSURF_FLIP_CONTROL.SURFACE_FLIP_PENDING
// bit clearing (a VUPDATE accepted the address); EARLIEST_INUSE is read too but only feeds the reuse rule (see rdna4scan::latch_observe).
static bool scan_poll_locked(bool byIrq) {
	uint32_t raw = 0;
	const uint64_t fcNow = dcn41_otg_get_frame_count(&gDcn.d, 0u, &raw) == DCN41_OK ? rdna4scan::fc_extend(gScan.fc, raw) : gScan.fc.v;
	if (!gScan.tbl.pendActive) return false;
	const uint32_t fcr = dcn_rreg(&gDcn, hubp_reg(kOffFlipControl, 0u));
	if (fcr == 0xFFFFFFFFu) return false;                               // a dead read is "still pending", never a latch
	if (!rdna4scan::latch_observe(gScan.tbl, (fcr & 0x100u) != 0u, fcNow)) return false;
	const uint64_t t = now_ns();
	if (gScan.firstLatchNs == 0) gScan.firstLatchNs = t;
	gScan.lastLatchNs = t;
	if (byIrq) gScan.latchIrq++; else gScan.latchPoll++;
	return true;
}

// The interrupt path (see the declaration before ihEntry). VUPDATE_NO_LOCK: one per frame; here it is the latch witness and the rate guard's input.
bool scanIrq(const struct dcn41_irq &irq, uint64_t nowNs, int *ar) {
	// Primary framebuffer VSTARTUP and HPD/HPD_RX have their own rate storm guards in ihEntry(); keep them out of scanout's budget.
	if (irq.kind == DCN41_IRQ_VSTARTUP || irq.kind == DCN41_IRQ_HPD || irq.kind == DCN41_IRQ_HPD_RX) return false;
	IOLock *l = gScan.lock;
	if (l == nullptr) return false;
	IOLockLock(l);
	if (!gScan.acquired) { IOLockUnlock(l); return false; }        // released between the caller's test and the lock: the caller acks
	gDcn.tag = "irqack";
	*ar = dcn41_irq_ack(&gDcn.d, irq);
	if (rdna4scan::storm_note(gScan.storm, nowNs)) {
		// Disable what we enabled; the restore itself sleeps, so the WATCHDOG THREAD performs it (never this handler).
		struct dcn41_irq off { gDcn.srcKind, gDcn.srcInst };
		gDcn.tag = "stormoff";
		(void)dcn41_irq_set(&gDcn.d, off, false);
		gDcn.srcEnabled = false;
		gDcn.stormTripped = true;
		if (off.kind == DCN41_IRQ_VUPDATE_NO_LOCK && off.inst == gDcn.primaryVblOtg) {
			__atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
			__atomic_store_n(&gDcn.primaryVblStorm.tripped, true, __ATOMIC_RELEASE);
		}
		gScan.stormTrips++;
		gScan.wantRestore = true; gScan.wantWhy = "IRQ storm guard (rate)";
		RDNA4LOG("rdna4scan: STORM GUARD - more than %u DCE interrupts in %llu ms; source disabled by the handler, console restore requested from the watchdog",
		       rdna4scan::kStormLimit, (unsigned long long)(rdna4scan::kStormWindowNs / 1000000ull));
	}
	if (irq.kind == DCN41_IRQ_VUPDATE_NO_LOCK && irq.inst == 0u) {
		gScan.vupdates++;
		if (!gScan.restoring && !scan_poll_locked(true)) rdna4scan::note_vupdate_no_latch(gScan.tbl);
	}
	IOLockUnlock(l);
	return true;
}

static volatile uint32_t gScanFams2FaultPending = 0u;

// Mirror active primary HUBP address-only flips to DMCUB FAMS2 v2.1 under caller's held
// rdna4_display_txn (never under gScan.lock). Fast-paths immediately when FAMS2 is inactive.
static bool scan_fams2_passthrough_flip(uint32_t activeOtg, uint64_t mc) {
	const uint32_t route = dcn_fams2_flip_route();
	if ((route & 0x80000000u) == 0u) return true;
	const uint8_t otg = static_cast<uint8_t>((route >> 8) & 0xffu);
	const uint32_t pipeMask = route & 0xffu;
	if (otg != activeOtg || activeOtg >= 4u || pipeMask != (1u << activeOtg)) {
		RDNA4LOG("rdna4scan: FAMS2 flip route mismatch (route=%#x, activeOtg=%u); disarming FAMS2",
		         route, activeOtg);
		return false;
	}
	dcn41_dmub_cmd cmd {};
	if (!rdna4fams2::build_graphics_flip(cmd, otg, pipeMask, mc, 0ull, false)) {
		RDNA4LOG("rdna4scan: FAMS2 flip build failed (mc=%#llx)", (unsigned long long)mc);
		return false;
	}
	const int rc = dcn_dal_dmub_submit_batch(&cmd, 1u, 5000u, nullptr);
	if (rc != DCN41_OK) {
		RDNA4LOG("rdna4scan: FAMS2 passthrough flip failed (mc=%#llx rc=%d)", (unsigned long long)mc, rc);
		return false;
	}
	return true;
}

// Restore the console plane. Idempotent. `force`: also act when nothing is acquired but HUBP0 is not on the console recorded earlier
// (the `dcnflip 0` escape after a restore that failed). `expectGen` nonzero: only if that acquisition is still the current one.
// out[0] = verified (1/0), out[1] = HUBP0's programmed address after. Returns 0.
static uint32_t scan_restore(const char *why, bool force, uint32_t expectGen, uint64_t *out) {
	using namespace rdna4scan;
	IOLock *l = gScan.lock;
	if (l == nullptr) { if (out) { out[0] = 1; out[1] = 0; } return 0; }
	IOLockLock(l);
	if (expectGen != 0u && gScan.gen != expectGen) { IOLockUnlock(l); if (out) { out[0] = 1; out[1] = 0; } return 0; }
	if (gScan.restoring) {
		// Another thread is restoring: wait for it (the lock is dropped around every wait), bounded at 2 s.
		for (uint32_t i = 0; i < 2000u && gScan.restoring; i++) { IOLockUnlock(l); IOSleep(1); IOLockLock(l); }
		uint64_t cur = 0;
		const bool ok = !gScan.restoring && !gScan.restoreFailed && gDcn.armed &&
		                dcn41_hubp_require_linear(&gDcn.d, 0u) == DCN41_OK &&
		                dcn41_hubp_read_primary_addr(&gDcn.d, 0u, &cur) == DCN41_OK && cur == gScan.consoleMc;
		IOLockUnlock(l);
		if (out) { out[0] = ok ? 1u : 0u; out[1] = cur; }
		return 0;
	}
	uint64_t plane = 0;
	const bool planeOk = gDcn.armed && dcn41_hubp_read_primary_addr(&gDcn.d, 0u, &plane) == DCN41_OK;
	const bool need = gScan.acquired || (force && gScan.haveConsole && planeOk && plane != gScan.consoleMc);
	if (!need) {
		// Nothing to do. The verdict is still honest: a console learned earlier that the plane is NOT on (a failed restore, or a stray
		// flip) reads as NOT verified, so an idempotent second Release never turns a failure into a success.
		const bool ok = !gScan.haveConsole || (planeOk && plane == gScan.consoleMc &&
		                                      dcn41_hubp_require_linear(&gDcn.d, 0u) == DCN41_OK);
		if (gScan.haveConsole && planeOk) gScan.restoreFailed = !ok;
		IOLockUnlock(l);
		if (out) { out[0] = ok ? 1u : 0u; out[1] = planeOk ? plane : 0; }
		return 0;
	}
	gScan.restoring = true;
	const uint64_t consoleMc = gScan.consoleMc;
	const uint64_t t0 = now_ns();
	uint64_t pres = gScan.tbl.presents, lat = gScan.tbl.latched, rep = gScan.tbl.replaced, rpt = gScan.tbl.repeats;
	bool verified = false;
	bool fams2FlipFailed = false;
	bool sendDmubFlip = false;
	// The machine (rdna4scan::restore_next) decides every step; this loop only performs them. The lock is held for register I/O only and is
	// dropped around every sleep, so the interrupt handler can never wait on a sleeper.
	RestoreSm sm;
	restore_begin(sm, consoleMc);
	RestoreAct act = restore_next(sm, false, 0ull, 0ull, true);
	while (act != kActDone) {
		if (act == kActProgram) {
			if (dcn41_hubp_require_linear(&gDcn.d, 0u) != DCN41_OK) break;
			gDcn.tag = "scanback";
			const int pr = dcn41_hubp_program_flip(&gDcn.d, 0u, consoleMc, 0u, false, false);
			if (pr != DCN41_OK) RDNA4LOG("rdna4scan: RESTORE attempt %u: programming the console %#llx returned %d", sm.attempts, (unsigned long long)consoleMc, pr);
			else sendDmubFlip = true;
			act = kActPoll;
			continue;
		}
		const uint32_t restoreOtg = gScan.otg;
		IOLockUnlock(l);
		if (sendDmubFlip) {
			sendDmubFlip = false;
			if (!scan_fams2_passthrough_flip(restoreOtg, consoleMc)) fams2FlipFailed = true;
		}
		IOSleep(1);                       // a VUPDATE latches within one frame; polled, never waited for by interrupt
		IOLockLock(l);
		bool pend = true; uint64_t early = 0, cur = 0;
		const bool rd = dcn41_hubp_is_flip_pending(&gDcn.d, 0u, &pend, &early) == DCN41_OK && dcn41_hubp_read_primary_addr(&gDcn.d, 0u, &cur) == DCN41_OK;
		act = restore_next(sm, rd, cur, early, pend);
	}
	const uint32_t attempts = sm.attempts;
	// (3) verification read and the state teardown, under the lock
	bool pend = true; uint64_t early = 0, cur = 0;
	const bool rd = dcn41_hubp_is_flip_pending(&gDcn.d, 0u, &pend, &early) == DCN41_OK && dcn41_hubp_read_primary_addr(&gDcn.d, 0u, &cur) == DCN41_OK;
	if (fams2FlipFailed) __atomic_store_n(&gScanFams2FaultPending, 1u, __ATOMIC_RELEASE);
	verified = !fams2FlipFailed && rd && restore_verified(cur, early, pend, consoleMc) &&
	           dcn41_hubp_require_linear(&gDcn.d, 0u) == DCN41_OK;
	if (gDcn.srcEnabled && gDcn.srcKind == (uint8_t)DCN41_IRQ_VUPDATE_NO_LOCK && gDcn.srcInst == 0u) {
		if (!(__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) && gDcn.primaryVblOtg == 0u)) {
			struct dcn41_irq off { gDcn.srcKind, gDcn.srcInst };
			gDcn.tag = "scanirqoff";
			(void)dcn41_irq_set(&gDcn.d, off, false);
		}
		gDcn.srcEnabled = false;
	}
	table_init(gScan.tbl, consoleMc, gScan.consoleBytes);
	gScan.acquired = false;
	gScan.modeChangeRelease = false;
	gScan.wantRestore = false; gScan.wantWhy = nullptr;
	gScan.restores++;
	if (!verified) gScan.restoreFailures++;
	gScan.restoreFailed = !verified;
	__atomic_store_n(&gScan.active, 0u, __ATOMIC_RELEASE);
	gScan.restoring = false;
	RDNA4LOG("rdna4scan: RESTORE (%s) -> console %#llx: plane reads %#llx, EARLIEST_INUSE %#llx, pending %d -> %s after %u attempt(s) in %llu us; "
	       "this session: presents %llu latched %llu replaced %llu repeats %llu",
	       why, (unsigned long long)consoleMc, (unsigned long long)cur, (unsigned long long)early, pend ? 1 : 0,
	       verified ? "VERIFIED" : "*** NOT VERIFIED - run `dcnflip 0` again, then reboot if it persists ***", attempts,
	       (unsigned long long)((now_ns() - t0) / 1000ull), (unsigned long long)pres, (unsigned long long)lat, (unsigned long long)rep, (unsigned long long)rpt);
	IOLockUnlock(l);
	if (out) { out[0] = verified ? 1u : 0u; out[1] = cur; }
	return 0;
}

// The watchdog thread: started by Acquire, one per acquisition. IRQ-INDEPENDENT: it polls the plane itself every 50 ms (which also keeps the
// Status counters honest when no interrupt arrives), restores after 5 s without a scanout call, and performs the restores the IRQ handler
// requests. It ends when its acquisition ends. (The pattern is the kext's other pollers: kernel_thread_start, IOSleep, fall off the end.)
static void scan_watchdog_loop(uint32_t myGen) {
	uint32_t refusals = 0;
	uint64_t lastVupdates = 0;
	bool haveLastVupdates = false;
	for (;;) {
		IOSleep(50);
		// Poll and geometry checks run under the shared fast lease; a restore
		// releases S first and re-acquires X via scan_restore's generation check.
		rdna4_display_fast_txn txn(false);
		if (!txn.ok) {
			if (!scanActive()) break;
			if (refusals++ < 8u)
				RDNA4LOG("rdna4scan: WATCHDOG round deferred: display transaction conflict; no register read attempted");
			continue;
		}
		IOLock *l = gScan.lock;
		if (l == nullptr) break;
		IOLockLock(l);
		if (!gScan.acquired || gScan.gen != myGen) { IOLockUnlock(l); break; }
		if (gScan.restoring) { IOLockUnlock(l); continue; }
		const bool vupdateStalled = haveLastVupdates && (gScan.vupdates == lastVupdates);
		lastVupdates = gScan.vupdates;
		haveLastVupdates = true;
		(void)scan_poll_locked(false);
		// The live plane must still be the one acquired (covers --hold, where no Present would notice): every 50 ms.
		ScanGeom g {};
		scan_read_geom(&g);
		const bool geomBad = rdna4scan::geom_check(g.w, g.h, g.pitchPx, g.fmt, g.sw, g.dcc) != rdna4scan::kGeomOk || g.w != gScan.width || g.h != gScan.height || g.pitchPx != gScan.pitchPx || g.fmt != gScan.fmt;
		const char *why = nullptr;
		if (gScan.wantRestore) why = gScan.wantWhy ? gScan.wantWhy : "requested";
		else if (geomBad) why = "live plane geometry changed";
		else if (rdna4scan::idle_expired(now_ns(), gScan.lastActivityNs)) why = "idle watchdog: 5 s without a scanout call";
		if (why) gScan.wdRestores++;
		// Heal both stalled VUPDATE and any ihEntry() lease collision during poll/geom reads before releasing txn.
		recoverVupdateAckUnderTxn(gScan.otg, vupdateStalled);
		IOLockUnlock(l);
		if (why) {
			txn.release();
			rdna4_display_txn xtxn(rdna4peer::kLeaseLocalDisplay);
			if (!xtxn.ok) {
				if (!scanActive()) break;
				continue;
			}
			RDNA4LOG("rdna4scan: WATCHDOG restoring the console: %s", why);
			(void)scan_restore(why, false, myGen, nullptr);
			xtxn.release();
			if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
				garnet_primary_fb_disarm_fams2_for_fault();
			}
			break;
		}
	}
}
static void scan_watchdog(void *arg, wait_result_t) {
	scan_watchdog_loop((uint32_t)(uintptr_t)arg);
	__atomic_fetch_sub(&gScan.watchdogAlive, 1u, __ATOMIC_RELEASE);   // the thread touches nothing of ours after this
}

uint32_t scanGeneration() { return gScan.gen; }
bool scanActive() {
	return __atomic_load_n(&gScan.active, __ATOMIC_SEQ_CST) != 0u;
}

// 0.0.618 (V1): the vblank timing sample (see dcn.hpp). Reads only: OTG_CONTROL / H,V_TOTAL / OTG_STATUS_POSITION / OTG_V_BLANK_START_END / DP_DTO0, through gLr (its write callback writes nothing).
// The raster constants are cached for 250 ms (a mode change shows within that, and an incoherent position - outside the cached raster - refuses the sample on its own). The cache words are
// plain 32/64-bit stores: perform runs on one thread at a time and a torn cache can only fail the coherence checks.
namespace {
struct VblCache { uint64_t atNs; uint64_t periodNs; uint32_t otg, hTot, vTot, valid; };
VblCache gVbl {};
constexpr uint64_t kVblCacheNs = 250ull * 1000000ull;
bool vbl_refresh(uint64_t nowNs) {
	gVbl.valid = 0u;
	struct dcn41_dev *d = &gLr.d;
	int otg = -1;
	uint32_t width = 0u, height = 0u;
	for (uint32_t i = 0; i < DCN41_NUM_PIPES; i++) {
		bool en = false; uint32_t w = 0u, h = 0u;
		if (dcn41_otg_get_active_size(d, i, &en, &w, &h) != DCN41_OK) return false;
		if (en) { otg = (int)i; width = w; height = h; break; }
	}
	if (otg < 0) return false;
	uint32_t ht1 = 0u, vt1 = 0u;
	if (dcn41_otg_get_totals(d, (uint32_t)otg, &ht1, &vt1) != DCN41_OK) return false;
	const uint32_t hTot = ht1 + 1u, vTot = vt1 + 1u;
	// Prefer the complete programmed DTO rate over a table's nominal clock.
	uint64_t pixHz = 0ull;
	if (!rdna4lr_dp_clock(&gLr, static_cast<uint32_t>(otg), &pixHz)) {
		uint32_t ha, va, ht, vt, hf, hs, vf, vs; uint64_t pc = 0;
		if (rdna4lr_live(&gLr, &ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &pc) != 0u && ht == hTot && vt == vTot) pixHz = pc;
	}
	if (!rdna4lr_raster_matches(&gLr, static_cast<uint32_t>(otg), width, height, hTot, vTot)) return false;
	const uint64_t p = rdna4disp::vbl_period_ns(hTot, vTot, pixHz);
	if (p == 0ull) return false;
	gVbl.otg = (uint32_t)otg; gVbl.hTot = hTot; gVbl.vTot = vTot; gVbl.periodNs = p; gVbl.atNs = nowNs; gVbl.valid = 1u;
	return true;
}
}  // namespace

bool vblSample(uint64_t *periodNs, uint64_t *delayNs, uint64_t *nowAbs) {
	if (!periodNs || !delayNs || !nowAbs || gLr.state != RDNA4LR_READY) return false;
	const uint64_t nowNs = now_ns();
	if (!gVbl.valid || nowNs - gVbl.atNs > kVblCacheNs || nowNs < gVbl.atNs) { if (!vbl_refresh(nowNs)) return false; }
	uint32_t vbs = 0, vbe = 0, h = 0, v = 0;
	const uint64_t abs0 = mach_absolute_time();
	if (dcn41_otg_get_scanoutpos(&gLr.d, gVbl.otg, &vbs, &vbe, &h, &v) != DCN41_OK) return false;
	uint64_t delay = 0;
	if (!rdna4disp::vbl_delay_ns(v, h, vbs, gVbl.hTot, gVbl.vTot, gVbl.periodNs, &delay)) { gVbl.valid = 0u; return false; }   // incoherent (a mode change?): re-read the raster next time
	*periodNs = gVbl.periodNs; *delayNs = delay; *nowAbs = abs0;
	return true;
}   // 0.0.617 (K6): lock-free

void scanEscape(const char *why) {
	if (gScan.lock == nullptr) return;
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		RDNA4LOG("rdna4scan: REFUSED escape (%s): no display transaction", why ? why : "?");
		return;
	}
	(void)scan_restore(why, true, 0u, nullptr);
	txn.release();
	if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
}

void scanEscapeModeChange(const char *why) {
	if (gScan.lock == nullptr) return;
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		RDNA4LOG("rdna4scan: REFUSED mode-change escape (%s): no display transaction", why ? why : "?");
		return;
	}
	(void)scan_restore(why, true, 0u, nullptr);
	IOLock *l = gScan.lock;
	if (l != nullptr) {
		IOLockLock(l);
		if (!gScan.acquired && !gScan.restoreFailed && !gScan.storm.tripped) {
			gScan.modeChangeRelease = true;
		}
		IOLockUnlock(l);
	}
	txn.release();
	if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
}

void scanLogState() {
	if (gScan.acquires == 0) return;
	RDNA4LOG("dcn-state: rdna4scan acquires %llu restores %llu (failed %llu) acquired %d gen %u console %#llx; this session presents %llu latched %llu replaced %llu "
	       "repeats %llu vupdates %llu (latched by irq %llu poll %llu) refused %llu geom-refused %llu watchdog restores %llu storm trips %llu",
	       (unsigned long long)gScan.acquires, (unsigned long long)gScan.restores, (unsigned long long)gScan.restoreFailures, gScan.acquired ? 1 : 0, gScan.gen,
	       (unsigned long long)gScan.consoleMc, (unsigned long long)gScan.tbl.presents, (unsigned long long)gScan.tbl.latched, (unsigned long long)gScan.tbl.replaced,
	       (unsigned long long)gScan.tbl.repeats, (unsigned long long)gScan.vupdates, (unsigned long long)gScan.latchIrq, (unsigned long long)gScan.latchPoll,
	       (unsigned long long)gScan.refused, (unsigned long long)gScan.geomRefused, (unsigned long long)gScan.wdRestores, (unsigned long long)gScan.stormTrips);
}

// ScanoutQuery: read-only, valid before Acquire. 0 or an IOReturn.
uint32_t scanQuery(struct rdna4n_scan_query *o) {
	using namespace rdna4scan;
	if (!gDcn.armed) return kNotReady;
	IOLock *l = scan_lock();
	if (l == nullptr) return kNoResources;
	IOLockLock(l);
	bzero(o, sizeof(*o));
	const int otg = lit_otg();
	ScanGeom g {};
	scan_read_geom(&g);
	uint32_t flags = 0;
	if (otg >= 0) flags |= RDNA4N_SCANQ_LIT;
	if (amdgpu::native_s1b_state().gate == rdna4native::kGateOn) flags |= RDNA4N_SCANQ_NATIVE;
	if (gScan.acquired) flags |= RDNA4N_SCANQ_ACQUIRED;
	if (otg == 0 && geom_check(g.w, g.h, g.pitchPx, g.fmt, g.sw, g.dcc) == kGeomOk) flags |= RDNA4N_SCANQ_GEOM_OK;
	struct dcn41_otg_timing tm {};
	struct dcn41_timing_decoded td {};
	if (otg >= 0 && dcn41_otg_read_timing(&gDcn.d, (uint32_t)otg, &tm) == DCN41_OK) {
		dcn41_otg_timing_decode(&tm, &td);
		o->h_active = td.h_active; o->v_active = td.v_active; o->h_total = td.h_total; o->v_total = td.v_total;
	}
	uint64_t pixHz = 0ull;
	if (otg >= 0 && rdna4lr_dp_clock(&gLr, static_cast<uint32_t>(otg), &pixHz)) flags |= RDNA4N_SCANQ_DTO_VALID;
	else {
		uint32_t ha, va, ht, vt, hf, hs, vf, vs; uint64_t pc = 0;
		if (otg >= 0 && liveRaster(&ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &pc) != 0u) pixHz = pc;
	}
	if (otg >= 0 && !rdna4lr_raster_matches(&gLr, static_cast<uint32_t>(otg), td.h_active, td.v_active, td.h_total, td.v_total)) {
		IOLockUnlock(l);
		return kNotReady;
	}
	uint32_t hdrRefWhite = 0u;
	if (garnet_primary_fb_hdr_state(&hdrRefWhite)) {
		flags |= RDNA4N_SCANQ_HDR10;
		o->hdr_ref_white_nits = hdrRefWhite;
	}
	o->pix_clk_khz = (uint32_t)(pixHz / 1000ull);
	o->refresh_mhz = (uint32_t)refresh_mhz(pixHz, td.h_total, td.v_total);
	o->pitch_px = g.pitchPx; o->hubp_format = g.fmt; o->sw_mode = g.sw; o->otg = otg >= 0 ? (uint32_t)otg : 0xFFFFFFFFu;
	o->dcc_en = g.dcc ? 1u : 0u;
	o->flags = flags;
	uint32_t raw = 0;
	const bool haveFc = dcn41_otg_get_frame_count(&gDcn.d, 0u, &raw) == DCN41_OK;
	o->frame_count = gScan.acquired ? (haveFc ? fc_extend(gScan.fc, raw) : gScan.fc.v) : (uint64_t)raw;
	uint64_t plane = 0, early = 0; bool pend = false;
	(void)dcn41_hubp_read_primary_addr(&gDcn.d, 0u, &plane);
	(void)dcn41_hubp_is_flip_pending(&gDcn.d, 0u, &pend, &early);
	o->console_mc = gScan.haveConsole ? gScan.consoleMc : plane;
	o->plane_mc = plane; o->earliest_mc = early;
	o->acquired = gScan.acquired ? 1u : 0u;
	o->plane_w = g.w; o->plane_h = g.h;
	IOLockUnlock(l);
	return kOk;
}

uint32_t scanAcquire(uint64_t out[2], uint32_t /*sess*/) {
	using namespace rdna4scan;
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) return kBusy;
	if (!gDcn.armed) return kNotReady;
	if (amdgpu::native_s1b_state().gate != rdna4native::kGateOn) return kNotReady;      // native boots only
	IOLock *l = scan_lock();
	if (l == nullptr) return kNoResources;
	IOLockLock(l);
	uint32_t rc = kOk;
	bool irqOn = false;
	do {
		if (gScan.acquired || gScan.restoring) { rc = kBusy; break; }
		if (gDcn.flipHeld || gDcn.srcEnabled) { RDNA4LOG("rdna4scan: Acquire refused: dcnflip's pattern or a DCN interrupt source is already in use"); rc = kBusy; break; }
		const int lit = lit_otg();
		if (lit != 0) { RDNA4LOG("rdna4scan: Acquire refused: OTG0 is not the lit OTG (lit=%d)", lit); rc = kNotReady; break; }
		gScan.otg = static_cast<uint32_t>(lit);
		ScanGeom g {};
		scan_read_geom(&g);
		const uint32_t gw = geom_check(g.w, g.h, g.pitchPx, g.fmt, g.sw, g.dcc);
		if (gw != kGeomOk) {
			RDNA4LOG("rdna4scan: Acquire refused: plane %ux%u pitch %u px fmt %u SW_MODE %u DCC_EN %d fails the geometry check (reason %u: 1 dims 2 format 3 tiling 4 DCC 5 pitch)",
			       g.w, g.h, g.pitchPx, g.fmt, g.sw, g.dcc ? 1 : 0, gw);
			rc = kUnsupported; break;
		}
		ScanExact ex {};
		scan_read_exact(&ex);
		if (!restore_exact(ex.vmid, ex.tmz, ex.flipType, ex.vpStart)) {
			RDNA4LOG("rdna4scan: Acquire refused: the console plane is not restorable exactly (VMID %u, TMZ %d, FLIP_TYPE %u, PRI_VIEWPORT_START %#x; all must be 0)", ex.vmid, ex.tmz ? 1 : 0, ex.flipType, ex.vpStart);
			rc = kUnsupported; break;
		}
		if (gDcn.d.scanout_hi == 0ull) { RDNA4LOG("rdna4scan: Acquire refused: no frame-buffer window was read at bind (fail closed)"); rc = kNotReady; break; }
		uint64_t cur = 0;
		if (dcn41_hubp_read_primary_addr(&gDcn.d, 0u, &cur) != DCN41_OK || cur == 0ull) { RDNA4LOG("rdna4scan: Acquire refused: HUBP0's primary address is unreadable (%#llx)", (unsigned long long)cur); rc = kNotReady; break; }
		if (cur < gDcn.d.scanout_lo || cur >= gDcn.d.scanout_hi) { RDNA4LOG("rdna4scan: Acquire refused: the console %#llx is outside the flip window, so it could not be restored", (unsigned long long)cur); rc = kNotReady; break; }
		if (gScan.haveConsole && cur != gScan.consoleMc) {
			RDNA4LOG("rdna4scan: Acquire refused: HUBP0 reads %#llx, not the console %#llx learned earlier - run `dcnflip 0` first", (unsigned long long)cur, (unsigned long long)gScan.consoleMc);
			rc = kBusy; break;
		}
		// HUBP0 must be showing what it was last told, with nothing pending: seed the request record from the programmed address (as fmSetExact).
		gDcn.d.hubp_request_addr[0] = cur; gDcn.d.hubp_request_valid[0] = 1;
		bool pend = true; uint64_t early = 0;
		if (dcn41_hubp_is_flip_pending(&gDcn.d, 0u, &pend, &early) != DCN41_OK || pend || early != cur) {
			RDNA4LOG("rdna4scan: Acquire refused: a flip is pending or HUBP0 is not fetching its programmed address (pending %d, EARLIEST_INUSE %#llx, programmed %#llx)",
			       pend ? 1 : 0, (unsigned long long)early, (unsigned long long)cur);
			rc = kBusy; break;
		}
		// The VUPDATE source (the latch witness). One source at a time, as dcnvbl.
		struct dcn41_irq on { (uint8_t)DCN41_IRQ_VUPDATE_NO_LOCK, 0u };
		gDcn.tag = "scanirq";
		if (dcn41_irq_set(&gDcn.d, on, true) != DCN41_OK) { RDNA4LOG("rdna4scan: Acquire refused: enabling VUPDATE_NO_LOCK on OTG0 failed"); rc = kNotReady; break; }
		irqOn = true;
		gDcn.srcEnabled = true; gDcn.srcKind = on.kind; gDcn.srcInst = on.inst;
		gDcn.enabledAtNs = now_ns(); gDcn.entriesAtEnable = gDcn.dceEntries; gDcn.stormTripped = false;
		gDcn.firstEntryNs = 0; gDcn.lastEntryNs = 0; gDcn.logBudget = kDceLogBudget;

		gScan.haveConsole = true;
		gScan.consoleMc = cur;
		gScan.consoleBytes = (uint64_t)g.pitchPx * 4ull * g.h;
		gScan.width = g.w; gScan.height = g.h; gScan.pitchPx = g.pitchPx; gScan.fmt = g.fmt;
		table_init(gScan.tbl, cur, gScan.consoleBytes);
		gScan.fc = FcExt{ 0, false };
		gScan.storm = Storm{ 0, 0, false };
		gScan.presentSeq = 0; gScan.vupdates = 0; gScan.latchIrq = 0; gScan.latchPoll = 0; gScan.refused = 0; gScan.geomRefused = 0;
		gScan.wdRestores = 0; gScan.stormTrips = 0;
		gScan.firstLatchNs = 0; gScan.lastLatchNs = 0; gScan.geomWarned = false;
		gScan.wantRestore = false; gScan.wantWhy = nullptr;
		uint32_t raw = 0;
		if (dcn41_otg_get_frame_count(&gDcn.d, 0u, &raw) == DCN41_OK) (void)fc_extend(gScan.fc, raw);
		gScan.lastActivityNs = now_ns();
		gScan.restoreFailed = false;
		gScan.gen++;
		gScan.acquires++;
		gScan.acquired = true;
		gScan.modeChangeRelease = false;
		__atomic_store_n(&gScan.active, 1u, __ATOMIC_SEQ_CST);
		thread_t th = nullptr;
		__atomic_fetch_add(&gScan.watchdogAlive, 1u, __ATOMIC_ACQ_REL);
		const kern_return_t kr = kernel_thread_start(&scan_watchdog, (void *)(uintptr_t)gScan.gen, &th);
		if (kr != KERN_SUCCESS) {
			__atomic_fetch_sub(&gScan.watchdogAlive, 1u, __ATOMIC_ACQ_REL);
			RDNA4LOG("rdna4scan: Acquire refused: the watchdog thread did not start (kr %#x)", kr);
			gScan.acquired = false;
			__atomic_store_n(&gScan.active, 0u, __ATOMIC_RELEASE);
			rc = kNotReady; break;
		}
		thread_deallocate(th);
		irqOn = false;   // owned by the acquisition now
		out[0] = cur; out[1] = gScan.fc.v;
		RDNA4LOG("rdna4scan: ACQUIRED gen %u: plane %ux%u pitch %u px %s (fmt %u) linear, console %#llx (%llu bytes), window [%#llx, %#llx), VUPDATE_NO_LOCK enabled on OTG0, frame %llu",
		       gScan.gen, g.w, g.h, g.pitchPx, g.fmt == kFmtArgb2101010 ? "ARGB2101010" : "ARGB8888", g.fmt,
		       (unsigned long long)cur, (unsigned long long)gScan.consoleBytes,
		       (unsigned long long)gDcn.d.scanout_lo, (unsigned long long)gDcn.d.scanout_hi, (unsigned long long)gScan.fc.v);
	} while (false);
	if (rc != kOk && irqOn) {
		struct dcn41_irq off { (uint8_t)DCN41_IRQ_VUPDATE_NO_LOCK, 0u };
		gDcn.tag = "scanirqoff";
		(void)dcn41_irq_set(&gDcn.d, off, false);
		gDcn.srcEnabled = false;
	}
	IOLockUnlock(l);
	return rc;
}

uint32_t scanRegister(bool boVis, uint64_t boMc, uint64_t boSize, uint64_t offset, uint32_t pitchBytes, uint32_t width, uint32_t height,
                      uint32_t format, uint64_t out[2], bool boDcc) {
	using namespace rdna4scan;
	IOLock *l = gScan.lock;
	if (l == nullptr) return kNotReady;
	IOLockLock(l);
	uint32_t rc = kOk;
	do {
		if (!gScan.acquired || gScan.restoring || gScan.wantRestore) { rc = kNotReady; break; }
		gScan.lastActivityNs = now_ns();
		ScanGeom g {};
		scan_read_geom(&g);
		if (geom_check(g.w, g.h, g.pitchPx, g.fmt, g.sw, g.dcc) != kGeomOk || g.w != gScan.width || g.h != gScan.height || g.pitchPx != gScan.pitchPx || g.fmt != gScan.fmt) { rc = kNotReady; break; }
		if (width != g.w || format != gScan.fmt) { rc = kBadArg; break; }
		const Fb fb { gDcn.d.scanout_lo, gDcn.d.scanout_hi, gScan.consoleMc, gScan.consoleBytes };
		uint64_t mc = 0, bytes = 0;
		rc = reg_bounds(BoRef{ boVis, boMc, boSize, boDcc }, offset, pitchBytes, height, g.pitchPx * 4u, g.h, fb, &mc, &bytes);
		if (rc != kOk) break;
		uint32_t slot = kNoSlot;
		rc = slot_register(gScan.tbl, mc, bytes, &slot);
		if (rc != kOk) break;
		out[0] = slot; out[1] = mc;
		RDNA4LOG("rdna4scan: REGISTER slot %u = MC %#llx (%llu bytes, BO offset %#llx)", slot, (unsigned long long)mc, (unsigned long long)bytes, (unsigned long long)offset);
	} while (false);
	IOLockUnlock(l);
	return rc;
}

uint32_t scanPresent(uint64_t slotIn, uint64_t flags, uint64_t out[3]) {
	using namespace rdna4scan;
	rdna4_display_fast_txn txn(false);
	if (!txn.ok) return kBusy;
	if (flags != 0ull || slotIn >= kMaxSlots) return kBadArg;
	IOLock *l = gScan.lock;
	if (l == nullptr) return kNotReady;
	IOLockLock(l);
	uint32_t rc = kOk;
	uint64_t flipMc = 0ull;
	do {
		if (!gScan.acquired) { rc = kNotReady; break; }
		if (gScan.restoring || gScan.wantRestore) { gScan.refused++; rc = kNotReady; break; }
		gScan.lastActivityNs = now_ns();
		ScanGeom g {};
		scan_read_geom(&g);
		if (geom_check(g.w, g.h, g.pitchPx, g.fmt, g.sw, g.dcc) != kGeomOk || g.w != gScan.width || g.h != gScan.height || g.pitchPx != gScan.pitchPx || g.fmt != gScan.fmt) {
			gScan.geomRefused++; gScan.refused++;
			if (!gScan.geomWarned) { gScan.geomWarned = true; RDNA4LOG("rdna4scan: Present refused: the live plane %ux%u pitch %u fmt %u SW_MODE %u DCC %d is no longer the acquired geometry", g.w, g.h, g.pitchPx, g.fmt, g.sw, g.dcc ? 1 : 0); }
			rc = kNotReady; break;
		}
		(void)scan_poll_locked(false);                      // resolve the previous Present first: a latch that the IRQ has not delivered yet is not "replaced"
		if (!gScan.tbl.s[slotIn].used) { rc = kNotFound; break; }
		uint64_t plane = 0, early = 0; bool pend = true;
		const bool planeOk = dcn41_hubp_read_primary_addr(&gDcn.d, 0u, &plane) == DCN41_OK;
		const bool earlyOk = dcn41_hubp_is_flip_pending(&gDcn.d, 0u, &pend, &early) == DCN41_OK;
		if (!present_target_reusable(gScan.tbl, (uint32_t)slotIn, plane, early, planeOk, earlyOk)) {
			gScan.refused++;
			rc = planeOk && earlyOk ? kBusy : kNotReady;
			if (gScan.refused <= 8ull || (gScan.refused & 255ull) == 0ull)
				RDNA4LOG("rdna4scan: Present reuse refused: slot %llu MC %#llx plane %#llx early %#llx front %u pending_slot %u hw_pending %d read_ok %d/%d refused %llu",
				       (unsigned long long)slotIn, (unsigned long long)gScan.tbl.s[slotIn].mc, (unsigned long long)plane, (unsigned long long)early,
				       gScan.tbl.front, gScan.tbl.pendActive ? gScan.tbl.pendSlot : kNoSlot, pend ? 1 : 0, planeOk ? 1 : 0, earlyOk ? 1 : 0, (unsigned long long)gScan.refused);
			break;
		}
		// The prior flip can latch after our poll while EARLIEST_INUSE still lags. Keep its slot protected until observed.
		if (gScan.tbl.pendActive) { gScan.refused++; rc = kBusy; break; }
		const Table saved = gScan.tbl;
		uint32_t raw = 0;
		const uint64_t fcNow = dcn41_otg_get_frame_count(&gDcn.d, 0u, &raw) == DCN41_OK ? fc_extend(gScan.fc, raw) : gScan.fc.v;
		const uint64_t id = gScan.presentSeq + 1ull;
		const uint64_t target = fcNow + 1ull;
		const uint64_t mc = present_begin(gScan.tbl, (uint32_t)slotIn, id, target);
		if (mc == 0ull || !flip_target_ok(gScan.tbl, mc)) { gScan.tbl = saved; gScan.refused++; rc = kBadArg; break; }
		gDcn.tag = "scanflip";
		const int fr = dcn41_hubp_program_flip(&gDcn.d, 0u, mc, 0u, false, false);
		if (fr != DCN41_OK) { gScan.tbl = saved; gScan.refused++; RDNA4LOG("rdna4scan: Present of slot %llu refused by the flip layer (%d)", (unsigned long long)slotIn, fr); rc = kNotReady; break; }
		flipMc = mc;
		gScan.presentSeq = id;
		out[0] = id; out[1] = target; out[2] = gScan.vupdates;
	} while (false);
	bool needFams2FaultDisarm = false;
	const uint32_t presentOtg = gScan.otg;
	if (rc == kOk && flipMc != 0ull) {
		IOLockUnlock(l);
		needFams2FaultDisarm = !scan_fams2_passthrough_flip(presentOtg, flipMc);
		IOLockLock(l);
	}
	// Heal any transient ihEntry() collision that raced with this held display lease
	// (including across DMUB FAMS2_FLIP wait) immediately before releasing the lease.
	recoverVupdateAckUnderTxn(presentOtg, false);
	IOLockUnlock(l);
	txn.release();
	if (needFams2FaultDisarm) garnet_primary_fb_disarm_fams2_for_fault();
	return rc;
}

uint32_t scanStatus(struct rdna4n_scan_status *o) {
	using namespace rdna4scan;
	IOLock *l = gScan.lock;
	if (l == nullptr || !gDcn.armed) return kNotReady;
	IOLockLock(l);
	bzero(o, sizeof(*o));
	if (gScan.acquired && !gScan.restoring) { gScan.lastActivityNs = now_ns(); (void)scan_poll_locked(false); }
	uint64_t plane = 0, early = 0; bool pend = false;
	const bool earlyOk = dcn41_hubp_is_flip_pending(&gDcn.d, 0u, &pend, &early) == DCN41_OK;
	const bool planeOk = dcn41_hubp_read_primary_addr(&gDcn.d, 0u, &plane) == DCN41_OK;
	uint32_t raw = 0;
	const bool haveFc = dcn41_otg_get_frame_count(&gDcn.d, 0u, &raw) == DCN41_OK;
	o->acquired = gScan.acquired ? 1u : 0u;
	o->flags = (gScan.restoring ? RDNA4N_SCANST_RESTORING : 0u) | (gScan.storm.tripped ? RDNA4N_SCANST_STORM : 0u) | (gScan.wantRestore ? RDNA4N_SCANST_WANT_RESTORE : 0u) | ((!gScan.acquired && gScan.modeChangeRelease) ? RDNA4N_SCANST_MODE_CHANGE : 0u);
	o->front_slot = gScan.tbl.front;
	o->pending_slot = gScan.tbl.pendActive ? gScan.tbl.pendSlot : kNoSlot;
	o->frame_count = gScan.acquired ? (haveFc ? fc_extend(gScan.fc, raw) : gScan.fc.v) : (uint64_t)raw;
	o->console_mc = gScan.haveConsole ? gScan.consoleMc : plane; o->plane_mc = plane; o->earliest_mc = early;
	o->presents = gScan.tbl.presents; o->latched = gScan.tbl.latched; o->replaced = gScan.tbl.replaced; o->repeats = gScan.tbl.repeats;
	o->vupdates = gScan.vupdates; o->latch_irq = gScan.latchIrq; o->latch_poll = gScan.latchPoll; o->refused = gScan.refused;
	o->first_latch_ns = gScan.firstLatchNs; o->last_latch_ns = gScan.lastLatchNs;
	const uint64_t t = now_ns();
	o->idle_ms = (gScan.acquired && t >= gScan.lastActivityNs) ? (t - gScan.lastActivityNs) / 1000000ull : 0ull;
	o->watchdog_restores = gScan.wdRestores; o->storm_trips = gScan.stormTrips; o->geom_refused = gScan.geomRefused;
	for (uint32_t i = 0; i < kMaxSlots; i++) {
		const Slot &s = gScan.tbl.s[i];
		rdna4n_scan_slot &d = o->slot[i];
		d.mc = s.mc; d.latched_frame = s.latchedFrame; d.used = s.used ? 1u : 0u; d.presents = s.presents; d.latches = s.latches;
		if (!s.used) continue;
		d.flags = ((gScan.tbl.pendActive && gScan.tbl.pendSlot == i) ? RDNA4N_SCANSLOT_PENDING : 0u) | (((earlyOk && early == s.mc) || (planeOk && plane == s.mc)) ? RDNA4N_SCANSLOT_INUSE : 0u) |
		          (present_target_reusable(gScan.tbl, i, plane, early, planeOk, earlyOk) ? RDNA4N_SCANSLOT_REUSABLE : 0u);
	}
	IOLockUnlock(l);
	return kOk;
}

uint32_t scanRelease(const char *why, uint64_t out[2]) {
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) { if (out) { out[0] = 0; out[1] = 0; } return rdna4scan::kBusy; }
	const uint32_t rc = scan_restore(why, false, 0u, out);
	txn.release();
	if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
	return rc;
}

// Return true if an active SubVP phantom pipe may currently be prefetching any slot in pinMask
// into MALL (or if phantom status/address is unreadable), forcing full console restore first.
static bool scan_subvp_phantom_busy_with(uint32_t pinMask) {
	const uint32_t route = dcn_fams2_flip_route();
	if ((route & 0x80000000u) == 0u) return false;
	const uint32_t ph = (route >> 16) & 0xffu;
	if (ph >= DCN41_NUM_PIPES) return false;
	if (!gDcn.armed) return true;
	const uint32_t otgOff = DCN41_OTG_OTG_CONTROL(ph);
	const uint32_t hubpOff = DCN41_HUBP_DCHUBP_CNTL(ph);
	if (otgOff == DCN41_BAD_OFFSET || hubpOff == DCN41_BAD_OFFSET) return true;
	const uint32_t otgCtl = dcn_rreg(&gDcn, gDcn.seg[2] + otgOff);
	const uint32_t hubpCtl = dcn_rreg(&gDcn, gDcn.seg[2] + hubpOff);
	if (otgCtl == UINT32_MAX || hubpCtl == UINT32_MAX) return true;
	constexpr uint32_t kOtgActiveMask =
		DCN41_OTG_OTG_CONTROL__OTG_MASTER_EN_MASK | (1u << 16);
	const bool otgLit = (otgCtl & kOtgActiveMask) != 0u;
	const bool hubpBlanked = (hubpCtl & DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) != 0u;
	if (!otgLit && hubpBlanked) return false;
	uint64_t phAddr = 0ull;
	if (dcn41_hubp_read_primary_addr(&gDcn.d, ph, &phAddr) != DCN41_OK) return true;
	for (uint32_t i = 0u; i < rdna4scan::kMaxSlots; ++i) {
		if (((pinMask >> i) & 1u) == 0u) continue;
		if (gScan.tbl.s[i].used && gScan.tbl.s[i].mc == phAddr) return true;
	}
	return false;
}

// A BO hosting scanout slots is going away (BoFree, the HUNG leak, the close of the session). rdna4scan::unpin_plan decides: alwaysFull (leak / close)
// or ANY slot that is shown (EARLIEST_INUSE) or pending forces the full restore FIRST, otherwise the slots are just dropped. pinGen is the
// scanGeneration() the pins were recorded under; a stale pin (an earlier acquisition) is a no-op. Returns 1 when the console was restored here.
// out (may be null) receives the restore's [verified, plane] when it ran.
uint32_t scanBoGone(uint32_t pinMask, uint32_t pinGen, bool alwaysFull, uint64_t *out) {
	using namespace rdna4scan;
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	// A refused transaction cannot prove the BO is no longer being scanned.
	// Report it as an unverified restore so the caller leaks the BO.
	if (!txn.ok) {
		if (out) { out[0] = 0; out[1] = 0; }
		return 2u;
	}
	IOLock *l = gScan.lock;
	if (l == nullptr) return 0u;
	IOLockLock(l);
	bool full = false;
	uint32_t rc = 0u;
	if (!gScan.acquired && gScan.gen == pinGen && gScan.restoreFailed) rc = 2u;   // an earlier restore did not verify: the plane may still scan this BO
	if (gScan.acquired && gScan.gen == pinGen) {
		uint64_t early = 0; bool pend = false;
		const bool ok = !gScan.restoring && dcn41_hubp_is_flip_pending(&gDcn.d, 0u, &pend, &early) == DCN41_OK;
		const bool forceFull = alwaysFull || gScan.restoring ||
		                       (!alwaysFull && pinMask != 0u && scan_subvp_phantom_busy_with(pinMask));
		const UnpinPlan plan = unpin_plan(gScan.tbl, (uint8_t)pinMask, forceFull, early, ok);
		full = plan.fullRelease;
		if (!full) {
			for (uint32_t i = 0; i < kMaxSlots; i++) {
				if (((plan.dropMask >> i) & 1u) == 0u) continue;
				(void)slot_unregister(gScan.tbl, i, early, ok);
				RDNA4LOG("rdna4scan: slot %u unregistered (its BO was freed while neither shown nor pending)", i);
			}
		}
	}
	IOLockUnlock(l);
	if (!full) return rc;
	uint64_t r[2] = { 1, 0 };
	(void)scan_restore("a BO with a scanout slot is being released", false, pinGen, r);
	txn.release();
	if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
	if (out) { out[0] = r[0]; out[1] = r[1]; }
	return r[0] != 0ull ? 1u : 2u;
}

bool modeTrialBusy() { return false; }

static void scan_shutdown_under_txn() {
	if (gScan.lock != nullptr) {
		uint64_t r[2] = { 1, 0 };
		(void)scan_restore("kext stop", true, 0u, r);
		for (uint32_t i = 0; i < 2000u && __atomic_load_n(&gScan.watchdogAlive, __ATOMIC_ACQUIRE) != 0u; i++) /*nolock*/ IOSleep(1);
		if (__atomic_load_n(&gScan.watchdogAlive, __ATOMIC_ACQUIRE) != 0u) RDNA4LOG("rdna4scan: kext stop: a watchdog thread is still alive after 2 s");
	}
	while (__atomic_load_n(&gScan.watchdogAlive, __ATOMIC_ACQUIRE) != 0u) {
		IOSleep(1);
	}
}

// Kext stop: restore the console (idempotent), then use a final unbounded
// quiescence barrier before the caller unmaps the registers. GarnetDriver::stop
// already holds the drain-exclusive Stop lease: ride it instead of attempting
// a differently-kinded LocalDisplay lease.
void scanShutdown() {
	if (rdna4displaytxn::held()) {
		scan_shutdown_under_txn();
		return;
	}
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		RDNA4LOG("scanShutdown REFUSED: no display transaction");
		return;
	}
	scan_shutdown_under_txn();
}

}  // namespace rdna4dcn
