// Behavioral contract test for the real ihEntry() body in dcn/dcn.cpp.
// The Makefile extracts only that function; everything it calls is a fake
// here.  A successful call must hold the local-display lease while the
// watchdog restore, scanIrq(), fallback ACK and storm disable run.  A refused
// lease must consume the entry without any of those paths or ACK statistics.
#include "dcn/dcn41_hpd_pure.h"
#include "dcn/dcn41_vbl_irq_pure.h"
#include <cstdint>
#include <cstdio>

#define RDNA4LOG(...) ((void)0)

static int gRun;
static int gFail;

static void expect(bool ok, const char *what) {
	gRun++;
	if (!ok) {
		gFail++;
		std::printf("FAIL: %s\n", what);
	}
}

static constexpr int DCN41_OK = 0;
static constexpr uint32_t DCN41_IH_CLIENT_DCE = 4u;
static constexpr uint32_t DCN41_NUM_PIPES = 4u;
static constexpr uint32_t DCN41_NUM_HPD = 4u;
static constexpr uint8_t DCN41_IRQ_NONE = 0;
static constexpr uint8_t DCN41_IRQ_HPD = 1;
static constexpr uint8_t DCN41_IRQ_HPD_RX = 2;
static constexpr uint8_t DCN41_IRQ_VSTARTUP = 4;
static constexpr uint8_t DCN41_IRQ_VUPDATE_NO_LOCK = 6;
static constexpr uint8_t DCN41_IRQ_KIND_COUNT = 8;

struct dcn41_irq {
	uint8_t kind;
	uint8_t inst;
};

static bool gTxnAllowed = true;
static bool gLeaseActive = false;
static uint32_t gTxnBegins;
static uint32_t gTxnEnds;
static bool gLastFastAckPriority = false;

struct rdna4_display_fast_txn {
	bool ok;
	explicit rdna4_display_fast_txn(bool ackPriority = false) {
		gTxnBegins++;
		gLastFastAckPriority = ackPriority;
		ok = gTxnAllowed;
		gLeaseActive = ok;
	}
	~rdna4_display_fast_txn() {
		if (ok) {
			gTxnEnds++;
			gLeaseActive = false;
		}
	}
	rdna4_display_fast_txn(const rdna4_display_fast_txn &) = delete;
	rdna4_display_fast_txn &operator=(const rdna4_display_fast_txn &) = delete;
};

struct DcnState {
	bool armed { false };
	uint32_t seg[5] { 0x12u, 0xc0u, 0x34c0u, 0x9000u, 0x02403c00u };
	int d {};
	uint64_t dceEntries { 0 };
	uint64_t dceByKind[DCN41_IRQ_KIND_COUNT] {};
	uint64_t dceVupdate[DCN41_NUM_PIPES] {};
	uint64_t dceVstartup[DCN41_NUM_PIPES] {};
	uint64_t dceUnclassified { 0 };
	uint64_t ackFailures { 0 };
	uint64_t irqRefusals { 0 };
	uint32_t irqRefusalLogs { 0 };
	uint64_t firstEntryNs { 0 };
	uint64_t lastEntryNs { 0 };
	uint32_t logBudget { 0 };
	bool flipHeld { false };
	uint32_t heldFrames { 0 };
	uint32_t heldFrameCap { 0 };
	uint64_t watchdogRestores { 0 };
	bool srcEnabled { false };
	bool stormTripped { false };
	uint8_t srcKind { 0 };
	uint8_t srcInst { 0 };
	uint64_t entriesAtEnable { 0 };
	bool primaryVblEnabled { false };
	uint8_t primaryVblOtg { 0 };
	bool irqAckRecoveryNeeded { false };
	rdna4vbl::RateStormGuard primaryVblStorm {};
	bool primaryHpdEnabled { false };
	uint8_t primaryHpdPin { 0 };
	uint32_t primaryHpdMask { 0 };
	bool hpdAckRecoveryNeeded { false };
	rdna4hpd::HpdStormGuard primaryHpdStorm[DCN41_NUM_HPD] {};
	const char *tag { "?" };
};

static DcnState gDcn;
static struct {
	uint32_t active;
	uint32_t otg;
} gScan;

static uint32_t gScanCalls;
static uint32_t gWatchdogCalls;
static uint32_t gAckCalls;
static uint32_t gIrqSetCalls;
static uint32_t gPrimaryVblCalls;
static uint32_t gPrimaryVblLastOtg;
static uint32_t gPrimaryHpdCalls;
static uint32_t gPrimaryHpdLastPin;
static bool gPrimaryHpdLastShort;
static bool gPrimaryHpdLastSense;
static uint32_t gFakeHpdStatus = rdna4hpd::kHpdConnectedMask;
static uint64_t gFakeNowNs = 42u;
static struct dcn41_irq gFakeIrq { DCN41_IRQ_VUPDATE_NO_LOCK, 0u };

static uint64_t now_ns() { return gFakeNowNs; }

static uint32_t dcn_rreg(void *, uint32_t) {
	expect(gLeaseActive, "DCN status read runs under the acquired lease");
	return gFakeHpdStatus;
}

static void garnet_primary_fb_notify_vbl(uint32_t otg) {
	gPrimaryVblCalls++;
	gPrimaryVblLastOtg = otg;
	expect(!gLeaseActive, "primary FB VBL notification runs AFTER releasing the display lease");
}

static void garnet_primary_fb_notify_hpd(uint32_t hpd, bool isShortPulse, bool senseHigh) {
	gPrimaryHpdCalls++;
	gPrimaryHpdLastPin = hpd;
	gPrimaryHpdLastShort = isShortPulse;
	gPrimaryHpdLastSense = senseHigh;
	expect(!gLeaseActive, "primary FB HPD notification runs AFTER releasing the display lease");
}

static struct dcn41_irq dcn41_ih_to_irq(uint32_t, uint32_t, uint32_t) {
	return gFakeIrq;
}

static void flip_restore(const char *) {
	gWatchdogCalls++;
	expect(gLeaseActive, "watchdog plane restore runs under the acquired lease");
	gDcn.flipHeld = false;
}

static bool scanIrq(const struct dcn41_irq &, uint64_t, int *ar) {
	gScanCalls++;
	expect(gLeaseActive, "scanIrq runs under the acquired lease");
	*ar = DCN41_OK;
	return true;
}

static int dcn41_irq_ack(int *, struct dcn41_irq) {
	gAckCalls++;
	expect(gLeaseActive, "fallback DCN ACK runs under the acquired lease");
	return DCN41_OK;
}

static int dcn41_irq_set(int *, struct dcn41_irq, bool) {
	gIrqSetCalls++;
	expect(gLeaseActive, "storm-guard source disable runs under the acquired lease");
	return DCN41_OK;
}

static constexpr uint64_t kDceStormCap = 200000u;

#include "dcn_irq_actual.inc"

static void reset_world() {
	gDcn = DcnState {};
	gScan.active = 0;
	gScan.otg = 0;
	gScanCalls = gWatchdogCalls = gAckCalls = gIrqSetCalls = 0;
	gPrimaryVblCalls = gPrimaryVblLastOtg = 0;
	gPrimaryHpdCalls = gPrimaryHpdLastPin = 0;
	gPrimaryHpdLastShort = gPrimaryHpdLastSense = false;
	gFakeHpdStatus = rdna4hpd::kHpdConnectedMask;
	gFakeNowNs = 42u;
	gFakeIrq = dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, 0u };
	gTxnAllowed = true;
	gLeaseActive = false;
	gTxnBegins = gTxnEnds = 0;
	gLastFastAckPriority = false;
}

static void contract_checks() {
	reset_world();
	expect(!ihEntry(0u, 1u, 2u), "a non-DCE entry falls through");
	expect(gTxnBegins == 0u, "a non-DCE entry never attempts a display transaction");

	reset_world();
	gTxnAllowed = false;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, 7u, 8u),
	       "an unarmed DCN entry keeps the original consumed result");
	expect(gTxnBegins == 0u, "an unarmed DCN entry keeps the original no-lease behavior");
	expect(gDcn.dceEntries == 1u && gDcn.dceUnclassified == 1u,
	       "an unarmed DCN entry keeps the original counters");

	reset_world();
	gDcn.armed = true;
	gScan.active = 1u;
	gDcn.flipHeld = true;
	gDcn.heldFrames = 0u;
	gDcn.heldFrameCap = 0u;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, 7u, 8u),
	       "a leased DCN entry is consumed");
	expect(gTxnBegins == 1u && gTxnEnds == 1u && !gLeaseActive && gLastFastAckPriority,
	       "the successful path creates and releases exactly one ACK-priority fast lease");
	expect(gScanCalls == 1u, "an active scanout path calls scanIrq once");
	expect(gWatchdogCalls == 1u && gDcn.watchdogRestores == 1u,
	       "the VUPDATE watchdog restore runs once");
	expect(gAckCalls == 0u, "scanIrq owns the ACK when it handles the entry");
	expect(gDcn.dceByKind[DCN41_IRQ_VUPDATE_NO_LOCK] == 1u,
	       "a successfully acknowledged entry keeps the normal kind count");
	expect(gDcn.ackFailures == 0u && gDcn.irqRefusals == 0u,
	       "the successful path changes neither failure counter");

	reset_world();
	gDcn.armed = true;
	gDcn.dceEntries = kDceStormCap + 1u;
	gDcn.srcEnabled = true;
	gDcn.srcKind = DCN41_IRQ_VSTARTUP;
	gDcn.srcInst = 1u;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, 9u, 10u),
	       "the fallback ACK path consumes the entry");
	expect(gScanCalls == 0u && gAckCalls == 1u,
	       "an inactive scanout path runs the fallback ACK once");
	expect(gIrqSetCalls == 1u, "the cumulative storm guard disables its source once");
	expect(gDcn.dceByKind[DCN41_IRQ_VUPDATE_NO_LOCK] == 1u,
	       "the fallback ACK path keeps the normal kind count");
	expect(gDcn.ackFailures == 0u,
	       "a successful fallback ACK does not increment ackFailures");

	reset_world();
	gTxnAllowed = false;
	gDcn.armed = true;
	gDcn.flipHeld = true;
	gDcn.heldFrames = 1u;
	gDcn.heldFrameCap = 0u;
	gDcn.dceEntries = kDceStormCap + 1u;
	gDcn.srcEnabled = true;
	gDcn.srcKind = DCN41_IRQ_VSTARTUP;
	gDcn.srcInst = 1u;
	const uint64_t entryBefore = gDcn.dceEntries;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, 11u, 12u),
	       "a refused lease consumes the DCN entry");
	expect(gTxnBegins == 1u && gTxnEnds == 0u && !gLeaseActive,
	       "the refused path attempts one lease and holds none");
	expect(gScanCalls == 0u && gWatchdogCalls == 0u && gAckCalls == 0u &&
	       gIrqSetCalls == 0u,
	       "a refused lease performs no ACK, plane, scanIrq or source write");
	expect(gDcn.flipHeld, "a refused lease does not pretend the plane was restored");
	expect(gDcn.dceEntries == entryBefore + 1u && gDcn.irqRefusals == 1u,
	       "the refused entry has its own count");
	expect(gDcn.irqRefusalLogs == 1u, "the refused entry has its own bounded log count");
	expect(gDcn.ackFailures == 0u,
	       "a refused lease is not reported as a failed ACK");
	for (uint8_t kind = 0; kind < DCN41_IRQ_KIND_COUNT; kind++)
		expect(gDcn.dceByKind[kind] == 0u,
		       "a refused lease does not increment an ACK kind counter");
	expect(gDcn.dceVupdate[0] == 0u && gDcn.dceVstartup[1] == 0u &&
	       gDcn.dceUnclassified == 0u,
	       "a refused lease does not increment per-source or unclassified ACK counters");
	expect(gDcn.irqAckRecoveryNeeded,
	       "a refused lease arms the watchdog ACK-recovery flag");

	// Stage 3A: primary VBL on VUPDATE_NO_LOCK dispatches AFTER releasing rdna4_display_txn
	// and works both standalone (gScan.active == 0) and shared with native scanout (gScan.active == 1).
	reset_world();
	gDcn.armed = true;
	gDcn.primaryVblEnabled = true;
	gDcn.primaryVblOtg = 0u;
	gDcn.irqAckRecoveryNeeded = true;
	gFakeIrq = dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, 0u };
	gFakeNowNs = 1000000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, 87u, 0u), "VUPDATE_NO_LOCK entry is consumed");
	expect(gAckCalls == 1u && gPrimaryVblCalls == 1u && gPrimaryVblLastOtg == 0u,
	       "primary VBL VUPDATE_NO_LOCK ACKs under lease and notifies FB outside lease");
	expect(!gDcn.irqAckRecoveryNeeded,
	       "successful VUPDATE_NO_LOCK ACK clears the ACK-recovery flag");
	expect(gTxnBegins == 1u && gTxnEnds == 1u && !gLeaseActive,
	       "primary VBL path releases the display lease cleanly");

	reset_world();
	gDcn.armed = true;
	gScan.active = 1u;
	gDcn.primaryVblEnabled = true;
	gDcn.primaryVblOtg = 0u;
	gFakeIrq = dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, 0u };
	gFakeNowNs = 1500000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, 87u, 0u), "shared scanout+primary VUPDATE_NO_LOCK is consumed");
	expect(gScanCalls == 1u && gAckCalls == 0u && gPrimaryVblCalls == 1u && gPrimaryVblLastOtg == 0u,
	       "shared VUPDATE_NO_LOCK serves scanIrq under lease AND notifies primary FB outside lease");

	// Stage 3A: primary VBL rate-based storm guard (> 1000/s) disables inside lease and skips notify.
	reset_world();
	gDcn.armed = true;
	gDcn.primaryVblEnabled = true;
	gDcn.primaryVblOtg = 0u;
	gDcn.primaryVblStorm.windowStartNs = 2000000000ULL;
	gDcn.primaryVblStorm.windowCount = rdna4vbl::kStormWindowMaxIrqs;
	gFakeIrq = dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, 0u };
	gFakeNowNs = 2100000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, 87u, 0u), "storm-tripping VUPDATE_NO_LOCK is consumed");
	expect(gIrqSetCalls == 1u && !gDcn.primaryVblEnabled && gDcn.primaryVblStorm.tripped,
	       "primary VBL storm guard disables DCN41_IRQ_VUPDATE_NO_LOCK inside lease when scanout is inactive");
	expect(gPrimaryVblCalls == 0u, "storm-tripping VUPDATE_NO_LOCK suppresses FB notification");

	// Primary HPD / HPD_RX dispatches AFTER releasing rdna4_display_txn and honors rate storm guard.
	reset_world();
	gDcn.armed = true;
	gDcn.primaryHpdEnabled = true;
	gDcn.primaryHpdPin = 1u;
	gDcn.hpdAckRecoveryNeeded = true;
	gFakeIrq = dcn41_irq { DCN41_IRQ_HPD, 1u };
	gFakeHpdStatus = rdna4hpd::kHpdConnectedMask;
	gFakeNowNs = 3000000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, rdna4hpd::kIhSrcHpd, 1u), "HPD entry is consumed");
	expect(gAckCalls == 1u && gPrimaryHpdCalls == 1u && gPrimaryHpdLastPin == 1u &&
	       !gPrimaryHpdLastShort && gPrimaryHpdLastSense,
	       "HPD ACKs under lease and notifies FB outside lease with delayed sense");
	expect(!gDcn.hpdAckRecoveryNeeded, "successful HPD ACK clears hpdAckRecoveryNeeded");

	reset_world();
	gDcn.armed = true;
	gDcn.primaryHpdEnabled = true;
	gDcn.primaryHpdPin = 1u;
	gFakeIrq = dcn41_irq { DCN41_IRQ_HPD_RX, 1u };
	gFakeHpdStatus = rdna4hpd::kHpdConnectedMask;
	gFakeNowNs = 3100000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, rdna4hpd::kIhSrcHpd, 7u), "HPD_RX entry is consumed");
	expect(gAckCalls == 1u && gPrimaryHpdCalls == 1u && gPrimaryHpdLastPin == 1u &&
	       gPrimaryHpdLastShort && gPrimaryHpdLastSense,
	       "HPD_RX ACKs under lease and notifies FB outside lease as short pulse");

	reset_world();
	gDcn.armed = true;
	gDcn.primaryHpdEnabled = true;
	gDcn.primaryHpdPin = 1u;
	gDcn.primaryHpdStorm[1].windowStartNs = 4000000000ULL;
	gDcn.primaryHpdStorm[1].windowCount = rdna4hpd::kHpdStormMaxIrqs;
	gFakeIrq = dcn41_irq { DCN41_IRQ_HPD, 1u };
	gFakeNowNs = 4100000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, rdna4hpd::kIhSrcHpd, 1u), "storm-tripping HPD entry is consumed");
	expect(gIrqSetCalls == 2u && !gDcn.primaryHpdEnabled && gDcn.primaryHpdStorm[1].tripped,
	       "HPD storm guard disables both HPD and HPD_RX inside lease");
	expect(gPrimaryHpdCalls == 0u, "storm-tripping HPD suppresses FB notification");

	// K-P1-6: All 4 HPD pins (0..3) armed via primaryHpdMask deliver IRQs for non-primary pins,
	// and storm trip on one pin masks only that pin while keeping remaining pins armed and delivering IRQs.
	reset_world();
	gDcn.armed = true;
	gDcn.primaryHpdEnabled = true;
	gDcn.primaryHpdPin = 0u;
	gDcn.primaryHpdMask = 0x0Fu;
	gFakeIrq = dcn41_irq { DCN41_IRQ_HPD, 3u };
	gFakeHpdStatus = rdna4hpd::kHpdConnectedMask;
	gFakeNowNs = 5000000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, rdna4hpd::kIhSrcHpd, 3u), "non-primary HPD3 entry consumed");
	expect(gPrimaryHpdCalls == 1u && gPrimaryHpdLastPin == 3u && gPrimaryHpdLastSense,
	       "all-4-pin HPD mask dispatches HPD3 to FB handler");

	gDcn.primaryHpdStorm[2].windowStartNs = 5000000000ULL;
	gDcn.primaryHpdStorm[2].windowCount = rdna4hpd::kHpdStormMaxIrqs;
	gFakeIrq = dcn41_irq { DCN41_IRQ_HPD, 2u };
	gFakeNowNs = 5100000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, rdna4hpd::kIhSrcHpd, 2u), "HPD2 storm entry consumed");
	expect(gIrqSetCalls == 2u && gDcn.primaryHpdMask == 0x0Bu && gDcn.primaryHpdEnabled &&
	       gDcn.primaryHpdStorm[2].tripped && !gDcn.primaryHpdStorm[0].tripped && !gDcn.primaryHpdStorm[3].tripped,
	       "HPD2 storm clears only bit 2 from primaryHpdMask and leaves other pin guards intact");

	// Legitimate IRQs on HPD0 and HPD3 MUST still dispatch cleanly after HPD2 trips storm.
	gFakeIrq = dcn41_irq { DCN41_IRQ_HPD, 0u };
	gFakeNowNs = 5200000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, rdna4hpd::kIhSrcHpd, 0u), "HPD0 follow-up entry consumed");
	expect(gPrimaryHpdCalls == 2u && gPrimaryHpdLastPin == 0u && gDcn.primaryHpdMask == 0x0Bu,
	       "HPD0 still fires cleanly after HPD2 storm trip");
	gFakeIrq = dcn41_irq { DCN41_IRQ_HPD, 3u };
	gFakeNowNs = 5300000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, rdna4hpd::kIhSrcHpd, 3u), "HPD3 follow-up entry consumed");
	expect(gPrimaryHpdCalls == 3u && gPrimaryHpdLastPin == 3u && gDcn.primaryHpdMask == 0x0Bu,
	       "HPD3 still fires cleanly after HPD2 storm trip");

	// K-P1-4: Non-OTG0 scanout preserves shared VUPDATE_NO_LOCK IRQ when primary VBL storm trips.
	reset_world();
	gDcn.armed = true;
	gScan.active = 1u;
	gScan.otg = 2u;
	gDcn.primaryVblEnabled = true;
	gDcn.primaryVblOtg = 2u;
	gDcn.primaryVblStorm.windowStartNs = 6000000000ULL;
	gDcn.primaryVblStorm.windowCount = rdna4vbl::kStormWindowMaxIrqs;
	gFakeIrq = dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, 2u };
	gFakeNowNs = 6100000000ULL;
	expect(ihEntry(DCN41_IH_CLIENT_DCE, 87u, 0u), "non-OTG0 shared VUPDATE storm entry consumed");
	expect(gIrqSetCalls == 0u && !gDcn.primaryVblEnabled,
	       "primary VBL storm on active scanout OTG2 keeps HW IRQ enabled for scanout");
}

int main() {
	contract_checks();
	std::printf("dcn_irq_contract_test: %d checks, %d failed\n", gRun, gFail);
	return gFail == 0 ? 0 : 1;
}
