// Behavioral checks for the DCN transaction boundaries around BO teardown and
// kext shutdown. The Makefile extracts the real function bodies from dcn.cpp;
// the hardware-facing calls below are fakes.
#include <cstdint>
#include <cstdio>

#include "dcn/garnet_display_lease.h"

#define RDNA4LOG(...) ((void)0)

static_assert(kDisplayLeaseWaitIters == 80u, "exclusive lease budget is 80 x 2 ms");
static_assert(kDisplayLeaseWaitMs == 160u, "exclusive lease waits 160 ms");

static int gRun;
static int gFail;

static void expect(bool ok, const char *what) {
	gRun++;
	if (!ok) {
		gFail++;
		std::printf("FAIL: %s\n", what);
	}
}

struct FakeLock {};
using IOLock = FakeLock;
using wait_result_t = int;
static FakeLock gLock;
static uint32_t gSleepCalls;
static bool gSleepHookPersistent;
static uint32_t gLockCalls;

static void IOLockLock(IOLock *) { gLockCalls++; }
static void IOLockUnlock(IOLock *) {}
static void (*gSleepHook)();
static void IOSleep(uint32_t) {
	gSleepCalls++;
	if (gSleepHook) {
		void (*hook)() = gSleepHook;
		if (!gSleepHookPersistent) gSleepHook = nullptr;
		hook();
	}
}

namespace rdna4peer {
static constexpr uint32_t kLeaseLocalDisplay = 5;
}

static bool gParentHeld;
static bool gLeaseHeld;
static bool gFastHeld;
static bool gTxnAllowed = true;
static bool gExclTxnAllowed = true;
static uint32_t gTxnBegins;
static uint32_t gTxnEnds;
static uint32_t gFastBegins;
static uint32_t gFastEnds;
static bool gRestoreSawFastReleased;

namespace rdna4displaytxn {
static bool held() { return gParentHeld || gLeaseHeld || gFastHeld; }
}  // namespace rdna4displaytxn

struct rdna4_display_txn {
	bool ok { false };
	bool owns { false };
	explicit rdna4_display_txn(uint32_t) {
		expect(!gFastHeld, "exclusive display txn must never be acquired while fast txn is still held");
		if (gParentHeld) {
			ok = true;
			return;
		}
		gTxnBegins++;
		ok = gTxnAllowed && gExclTxnAllowed;
		if (ok) {
			owns = true;
			gLeaseHeld = true;
		}
	}
	void release() {
		if (ok) {
			if (owns) {
				gTxnEnds++;
				gLeaseHeld = false;
				owns = false;
			}
			ok = false;
		}
	}
	~rdna4_display_txn() { release(); }
	rdna4_display_txn(const rdna4_display_txn &) = delete;
	rdna4_display_txn &operator=(const rdna4_display_txn &) = delete;
};

struct rdna4_display_fast_txn {
	bool ok { false };
	explicit rdna4_display_fast_txn(bool = false) {
		gFastBegins++;
		ok = gTxnAllowed;
		if (ok) gFastHeld = true;
	}
	void release() {
		if (ok) {
			gFastEnds++;
			gFastHeld = false;
			ok = false;
		}
	}
	~rdna4_display_fast_txn() { release(); }
	rdna4_display_fast_txn(const rdna4_display_fast_txn &) = delete;
	rdna4_display_fast_txn &operator=(const rdna4_display_fast_txn &) = delete;
};

namespace rdna4scan {
static constexpr uint32_t kMaxSlots = 3u;
struct Slot {
	uint64_t mc;
	uint64_t bytes;
	bool used;
};
struct Table {
	Slot s[kMaxSlots] {};
};
struct UnpinPlan {
	uint8_t dropMask;
	bool fullRelease;
};
static bool gLastUnpinAlwaysFull = false;
static UnpinPlan unpin_plan(const Table &, uint8_t, bool alwaysFull, uint64_t, bool) {
	gLastUnpinAlwaysFull = alwaysFull;
	return UnpinPlan { 0u, alwaysFull };
}
static bool slot_unregister(Table &, uint32_t, uint64_t, bool) { return true; }
static constexpr uint32_t kGeomOk = 0u;
static uint32_t geom_check(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool) { return kGeomOk; }
static bool idle_expired(uint64_t, uint64_t) { return false; }
}  // namespace rdna4scan

struct dcn41_state {};
struct DcnGlobals {
	dcn41_state d;
};
static DcnGlobals gDcn;

static uint32_t gRestoreCalls;
static uint32_t gScanPollCalls;
static uint32_t gScanGeomCalls;
static uint32_t gAckRecovCalls;
static uint32_t gAckRecovHwChecks;
static bool gScanActive;
static constexpr int DCN41_OK = 0;

namespace rdna4dcn {
struct ScanGeom {
	uint32_t w, h, pitchPx, fmt, sw;
	bool dcc;
};
struct ScanGlobals {
	IOLock *lock;
	bool acquired;
	uint32_t gen;
	bool restoreFailed;
	bool restoring;
	bool wantRestore;
	const char *wantWhy;
	uint32_t width, height, pitchPx, fmt;
	uint32_t otg { 0u };
	uint32_t hubp { 0u };
	uint64_t lastActivityNs;
	uint64_t wdRestores;
	uint64_t vupdates;
	rdna4scan::Table tbl;
	volatile uint32_t watchdogAlive;
};
static ScanGlobals gScan;

static bool scanActive() { return gScanActive; }
static uint64_t now_ns() { return 1000u; }
static void recoverVupdateAckUnderTxn(uint32_t otg, bool checkHwStatus) {
	expect(rdna4displaytxn::held(), "recoverVupdateAckUnderTxn only runs under a held display transaction");
	expect(otg == gScan.otg, "scan watchdog recovers VUPDATE ACK on the active OTG");
	gAckRecovCalls++;
	expect(gScanPollCalls == gAckRecovCalls && gScanGeomCalls == gAckRecovCalls,
	       "scan watchdog heals VUPDATE ACK after poll and geometry MMIO reads before releasing lease");
	if (checkHwStatus) gAckRecovHwChecks++;
}
static uint32_t gLiveFmt = 8u;
static void scan_poll_locked(bool) { gScanPollCalls++; }
static void scan_read_geom(ScanGeom *g) {
	gScanGeomCalls++;
	*g = ScanGeom { gScan.width, gScan.height, gScan.pitchPx, gLiveFmt, 0u, false };
}
static uint32_t gScanFams2FaultDisarms;
static bool gPhantomBusy;
static bool gRestoreSetsFams2Fault;
static volatile uint32_t gScanFams2FaultPending;
static bool scan_subvp_phantom_busy_with(uint32_t) { return gPhantomBusy; }
static void garnet_primary_fb_disarm_fams2_for_fault() {
	expect(!rdna4displaytxn::held(), "FAMS2 fault disarm runs strictly after txn.release()");
	gScanFams2FaultDisarms++;
}
static void clear_pending_fams2_fault() {
	if (__atomic_exchange_n(&gScanFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
}
static uint32_t gLastFlipPendingHubp = 0xFFFFFFFFu;
static bool gLastRestoreModeChange = false;
static int dcn41_hubp_is_flip_pending(dcn41_state *, uint32_t hubp, bool *, uint64_t *) {
	gLastFlipPendingHubp = hubp;
	return 0;
}
static uint32_t scan_restore(const char *, bool, uint32_t, uint64_t *,
                             uint32_t = 0u, bool modeChange = false) {
	gRestoreCalls++;
	gLastRestoreModeChange = modeChange;
	gRestoreSawFastReleased = !gFastHeld && (gLeaseHeld || gParentHeld);
	if (gRestoreSetsFams2Fault) __atomic_store_n(&gScanFams2FaultPending, 1u, __ATOMIC_RELEASE);
	return 0u;
}

#include "dcn_txn_boundaries_actual.inc"

}  // namespace rdna4dcn

static void reset_world() {
	gParentHeld = false;
	gLeaseHeld = false;
	gFastHeld = false;
	gTxnAllowed = true;
	gExclTxnAllowed = true;
	gTxnBegins = gTxnEnds = 0;
	gFastBegins = gFastEnds = 0;
	gRestoreSawFastReleased = false;
	gRestoreCalls = 0;
	gSleepCalls = 0;
	gScanPollCalls = gScanGeomCalls = gAckRecovCalls = gAckRecovHwChecks = 0;
	gScanActive = false;
	gLockCalls = 0;
	rdna4scan::gLastUnpinAlwaysFull = false;
	rdna4dcn::gScanFams2FaultDisarms = 0u;
	rdna4dcn::gPhantomBusy = false;
	rdna4dcn::gRestoreSetsFams2Fault = false;
	rdna4dcn::gScanFams2FaultPending = 0u;
	rdna4dcn::gLastRestoreModeChange = false;
	gSleepHook = nullptr;
	gSleepHookPersistent = false;
	rdna4dcn::gScan = rdna4dcn::ScanGlobals {};
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.fmt = 8u;
	rdna4dcn::gLiveFmt = 8u;
}

static void bo_gone_checks() {
	reset_world();
	gTxnAllowed = false;
	uint64_t out[2] = { 11u, 22u };
	expect(rdna4dcn::scanBoGone(1u, 7u, true, out) == 2u,
	       "a DP BO teardown without a transaction is reported unverified");
	expect(out[0] == 0u && out[1] == 0u,
	       "a refused DP BO teardown clears both restore outputs");
	expect(gRestoreCalls == 0u, "a refused DP BO teardown does not attempt a restore");

	reset_world();
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 7u;
	rdna4dcn::gPhantomBusy = true;
	rdna4dcn::gRestoreSetsFams2Fault = true;
	expect(rdna4dcn::scanBoGone(1u, 7u, false, out) == 1u,
	       "busy SubVP phantom promotes non-full scanBoGone to full console restore");
	expect(rdna4scan::gLastUnpinAlwaysFull && gRestoreCalls == 1u &&
	       gTxnBegins == 1u && gTxnEnds == 1u && rdna4dcn::gScanFams2FaultDisarms == 1u,
	       "scanBoGone disarms FAMS2 fault strictly after txn.release()");
}

static void shutdown_checks() {
	reset_world();
	gParentHeld = true;
	rdna4dcn::scanShutdown();
	expect(gTxnBegins == 0u, "scanShutdown rides a same-thread parent lease without begin()");
	expect(gRestoreCalls == 1u,
	       "scanShutdown completes the DP shutdown body under the parent lease");

	reset_world();
	rdna4dcn::scanShutdown();
	expect(gTxnBegins == 1u && gTxnEnds == 1u,
	       "scanShutdown starts and releases one LocalDisplay transaction when no parent exists");
	expect(gRestoreCalls == 1u,
	       "scanShutdown completes its shutdown body under the LocalDisplay transaction");

	reset_world();
	gTxnAllowed = false;
	rdna4dcn::scanShutdown();
	expect(gTxnBegins == 1u && gTxnEnds == 0u,
	       "scanShutdown attempts exactly one transaction when none is held");
	expect(gRestoreCalls == 0u,
	       "scanShutdown performs no shutdown work when its transaction is refused");
}

static void shutdown_barrier_checks() {
	reset_world();
	gParentHeld = true;
	rdna4dcn::gScan.watchdogAlive = 1u;
	gSleepHookPersistent = true;
	gSleepHook = [] {
		if (rdna4dcn::gScan.watchdogAlive) rdna4dcn::gScan.watchdogAlive--;
	};
	rdna4dcn::scanShutdown();
	expect(rdna4dcn::gScan.watchdogAlive == 0u && gSleepCalls >= 1u,
	       "scanShutdown waits until the scan watchdog thread exits");
}

static void watchdog_checks() {
	// Legacy modetrial and disp2/scanX watchdogs are retired; replaced by direct scanout.
	// Active DP scan_watchdog coverage runs in scan_watchdog_checks().
}

static void scan_watchdog_checks() {
	reset_world();
	gTxnAllowed = false;
	gScanActive = true;
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 7u;
	rdna4dcn::gScan.watchdogAlive = 1u;
	gSleepHook = [] { gScanActive = false; };
	rdna4dcn::scan_watchdog((void *)7u, 0);
	expect(gFastBegins != 0u && gTxnBegins == 0u && gScanPollCalls == 0u && gScanGeomCalls == 0u && gRestoreCalls == 0u && gLockCalls == 0u,
	       "a transaction-refused scan watchdog performs no register read or restore");
	expect(rdna4dcn::gScan.watchdogAlive == 0u,
	       "a transaction-refused scan watchdog clears its alive count before return");

	reset_world();
	gScanActive = true;
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 8u;
	rdna4dcn::gScan.wantRestore = true;
	rdna4dcn::gScan.watchdogAlive = 1u;
	rdna4dcn::gRestoreSetsFams2Fault = true;
	rdna4dcn::scan_watchdog((void *)8u, 0);
	expect(gFastBegins == 1u && gFastEnds == 1u && gTxnBegins == 1u && gTxnEnds == 1u &&
	       gRestoreSawFastReleased && rdna4dcn::gScanFams2FaultDisarms == 1u,
	       "an admitted scan watchdog polls under fast lease, releases fast before exclusive restore, and disarms FAMS2 after X release");
	expect(gScanPollCalls == 1u && gScanGeomCalls == 1u && gRestoreCalls == 1u,
	       "the scan watchdog runs poll and geometry under fast lease and restore under exclusive lease");
	expect(gAckRecovCalls == 1u && gAckRecovHwChecks == 0u,
	       "first watchdog round checks ACK recovery flag under lease without assuming stall");
	expect(rdna4dcn::gScan.watchdogAlive == 0u,
	       "the admitted scan watchdog publishes its exit for the stop join");

	// Regression for permanent 0x5048 wedge: when vupdates stops advancing across two 50 ms
	// watchdog ticks, the watchdog must invoke hardware-status ACK recovery under the lease.
	reset_world();
	gScanActive = true;
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 9u;
	rdna4dcn::gScan.vupdates = 42u;
	rdna4dcn::gScan.watchdogAlive = 1u;
	gSleepHookPersistent = true;
	gSleepHook = [] {
		if (gSleepCalls >= 3u) rdna4dcn::gScan.acquired = false;
	};
	rdna4dcn::scan_watchdog((void *)9u, 0);
	expect(gAckRecovCalls == 2u && gAckRecovHwChecks == 1u,
	       "stalled vupdates across watchdog ticks triggers leased hardware-status ACK recovery");

	// Non-zero active OTG receives post-MMIO VUPDATE ACK recovery on its own pipe index.
	reset_world();
	gScanActive = true;
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 10u;
	rdna4dcn::gScan.otg = 2u;
	rdna4dcn::gScan.watchdogAlive = 1u;
	gSleepHookPersistent = true;
	gSleepHook = [] {
		if (gSleepCalls >= 2u) rdna4dcn::gScan.acquired = false;
	};
	rdna4dcn::scan_watchdog((void *)10u, 0);
	expect(gAckRecovCalls == 1u && gScanPollCalls == 1u && gScanGeomCalls == 1u,
	       "non-zero OTG watchdog round runs post-MMIO VUPDATE ACK recovery once");

	// Live plane format drift (ARGB8888 <-> ARGB2101010) must trip geomBad and trigger restore.
	reset_world();
	gScanActive = true;
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 11u;
	rdna4dcn::gScan.fmt = 8u;
	rdna4dcn::gLiveFmt = 10u;
	rdna4dcn::gScan.watchdogAlive = 1u;
	rdna4dcn::scan_watchdog((void *)11u, 0);
	expect(gRestoreCalls == 1u && rdna4dcn::gScan.wdRestores == 1u,
	       "watchdog trips geomBad and restores when live plane format drifts 8 -> 10");

	reset_world();
	gScanActive = true;
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 12u;
	rdna4dcn::gScan.fmt = 10u;
	rdna4dcn::gLiveFmt = 8u;
	rdna4dcn::gScan.watchdogAlive = 1u;
	rdna4dcn::scan_watchdog((void *)12u, 0);
	expect(gRestoreCalls == 1u && rdna4dcn::gScan.wdRestores == 1u,
	       "watchdog trips geomBad and restores when live plane format drifts 10 -> 8");

	reset_world();
	gScanActive = true;
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 13u;
	rdna4dcn::gScan.fmt = 10u;
	rdna4dcn::gLiveFmt = 10u;
	rdna4dcn::gScan.watchdogAlive = 1u;
	gSleepHookPersistent = true;
	gSleepHook = [] {
		if (gSleepCalls >= 2u) rdna4dcn::gScan.acquired = false;
	};
	rdna4dcn::scan_watchdog((void *)13u, 0);
	expect(gRestoreCalls == 0u && rdna4dcn::gScan.wdRestores == 0u,
	       "watchdog allows steady matching ARGB2101010 (fmt 10) scanout without restore");

	// Lease contention on exclusive restore must NOT poison gScan.wdRestores while
	// DPMS/modeset holds the display lease and completes a clean mode-change release.
	reset_world();
	gScanActive = true;
	gExclTxnAllowed = false;
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 15u;
	rdna4dcn::gScan.wantRestore = true;
	rdna4dcn::gScan.watchdogAlive = 1u;
	gSleepHookPersistent = true;
	gSleepHook = [] {
		if (gSleepCalls >= 2u) {
			gScanActive = false;
			rdna4dcn::gScan.acquired = false;
		}
	};
	rdna4dcn::scan_watchdog((void *)15u, 0);
	expect(gTxnBegins >= 1u && gRestoreCalls == 0u &&
	       rdna4dcn::gScan.wdRestores == 0u && rdna4dcn::gScan.watchdogAlive == 0u,
	       "contended exclusive lease during watchdog restore never poisons wdRestores");

	// K-P1-4: scanBoGone queries gScan.hubp (non-0 HUBP) rather than hardcoded HUBP0.
	reset_world();
	rdna4dcn::gScan.lock = &gLock;
	rdna4dcn::gScan.acquired = true;
	rdna4dcn::gScan.gen = 14u;
	rdna4dcn::gScan.otg = 2u;
	rdna4dcn::gScan.hubp = 3u;
	rdna4dcn::gLastFlipPendingHubp = 0xFFFFFFFFu;
	uint64_t out[2] {};
	(void)rdna4dcn::scanBoGone(1u, 14u, false, out);
	expect(rdna4dcn::gLastFlipPendingHubp == 3u,
	       "scanBoGone reads flip-pending state from parameterized gScan.hubp (HUBP3)");
}

static void mode_change_escape_checks() {
	// Standalone call acquires/releases one exclusive txn, marks restore as modeChange,
	// and disarms any pending FAMS2 fault strictly after txn release.
	reset_world();
	rdna4dcn::gRestoreSetsFams2Fault = true;
	rdna4dcn::scanEscapeModeChange("modeset");
	expect(gTxnBegins == 1u && gTxnEnds == 1u && gRestoreCalls == 1u &&
	       rdna4dcn::gLastRestoreModeChange && rdna4dcn::gScanFams2FaultDisarms == 1u,
	       "standalone scanEscapeModeChange passes modeChange=true and disarms FAMS2 fault after txn release");

	// Nested under a parent modeset display lease: rides the parent lease without
	// calling begin() and never disarms FAMS2 while the parent lease is held.
	reset_world();
	gParentHeld = true;
	rdna4dcn::gRestoreSetsFams2Fault = true;
	rdna4dcn::scanEscapeModeChange("modeset");
	expect(gTxnBegins == 0u && gTxnEnds == 0u && gRestoreCalls == 1u &&
	       rdna4dcn::gLastRestoreModeChange && rdna4dcn::gScanFams2FaultDisarms == 0u,
	       "nested scanEscapeModeChange rides parent modeset lease and skips SMU fault disarm while lease is held");
}

int main() {
	bo_gone_checks();
	shutdown_checks();
	shutdown_barrier_checks();
	watchdog_checks();
	scan_watchdog_checks();
	mode_change_escape_checks();
	std::printf("dcn_txn_boundary_test: %d checks, %d failed\n", gRun, gFail);
	return gFail == 0 ? 0 : 1;
}
