// vmid_pool_test.cpp — Host tests for rdna4vmid::Pool and rdna4sparsept.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "amd/rdna4_sparse_pt_pure.h"
#include "amd/rdna4_vmid_pool.h"

namespace {

int gChecks = 0;
int gFails = 0;

void check(bool cond, const char *msg) {
	++gChecks;
	if (!cond) {
		++gFails;
		std::printf("FAIL: %s\n", msg);
	}
}

struct FenceMock {
	uint64_t completed[rdna4vmid::kMaxDomains] {};
	static bool reached(void *ctx, uint32_t domain, uint64_t seq) {
		const auto *self = static_cast<const FenceMock *>(ctx);
		return domain < rdna4vmid::kMaxDomains && self->completed[domain] >= seq;
	}
};

void test_vmid_pool_exact_ack_and_quarantine() {
	FenceMock fence {};
	rdna4vmid::Pool pool;
	// Reserve VMID 8 (e.g. kernel bring-up self-test VMID) and always VMID 0.
	pool.init(&FenceMock::reached, &fence, 1u << 8);

	rdna4vmid::Grant g {};
	check(pool.grab(0u, 0x1000u, 1u, g) == rdna4vmid::Result::Exhausted, "zero owner rejected");

	const uintptr_t clientA = 0x1001u;
	const uintptr_t clientB = 0x2002u;
	check(pool.grab(clientA, 0xaaaa0000u, 10u, g) == rdna4vmid::Result::Ok, "clientA initial bind");
	const uint32_t vmidA = g.vmid;
	check(vmidA >= 1u && vmidA <= 15u && vmidA != 8u, "reservedMask and VMID 0 excluded");
	check(g.rebind && g.flush && g.flushSeq == 10u, "initial bind requests rebind + exact flushSeq");
	check(pool.vmidOf(clientA) == vmidA && pool.vmidOf(clientB) == 0u, "vmidOf reports active owner");

	// Stale/wrong/non-matching flushComplete rejected.
	check(!pool.flushComplete(clientB, vmidA, 10u), "wrong owner flushComplete rejected");
	check(!pool.flushComplete(clientA, vmidA, 9u), "older seq flushComplete rejected");
	check(!pool.flushComplete(clientA, vmidA, 11u), "future seq flushComplete rejected");
	check(!pool.flushComplete(clientA, 0u, 10u), "VMID 0 flushComplete rejected");

	// Client removes a PTE while first bind/flush was still unacknowledged (boundSeq == 0) -> must force rebind!
	rdna4vmid::Grant g2 {};
	check(pool.grab(clientA, 0xaaaa0000u, 11u, g2) == rdna4vmid::Result::Ok, "clientA reuse with newer tlbSeq");
	check(g2.vmid == vmidA && g2.rebind && g2.flush && g2.flushSeq == 11u,
	      "reuse while boundSeq == 0 preserves VMID, forces rebind, and updates pending flushSeq to 11");
	// Completion of the older seq=10 must NOT mark seq=11 flushed!
	check(!pool.flushComplete(clientA, vmidA, 10u), "stale in-flight ack (10) rejected against flushSeq=11");
	check(pool.flushComplete(clientA, vmidA, 11u), "exact ack (11) accepted");
	check(!pool.flushComplete(clientA, vmidA, 11u), "duplicate ack rejected when nothing pending");

	// Once boundSeq > 0 (11), a newer tlbSeq (12) requests flush WITHOUT rebind.
	rdna4vmid::Grant g2b {};
	check(pool.grab(clientA, 0xaaaa0000u, 12u, g2b) == rdna4vmid::Result::Ok, "clientA reuse after boundSeq>0");
	check(g2b.vmid == vmidA && !g2b.rebind && g2b.flush && g2b.flushSeq == 12u,
	      "reuse after initial bind committed skips rebind and requests flush");
	check(pool.flushComplete(clientA, vmidA, 12u), "ack (12) accepted");

	// Reuse at same tlbSeq requires no flush.
	check(pool.grab(clientA, 0xaaaa0000u, 12u, g2) == rdna4vmid::Result::Ok, "clean reuse");
	check(!g2.flush && !g2.rebind && g2.vmid == vmidA, "clean reuse skips flush and rebind");

	// Synchronous PT mutation flushed via noteFlushed advances boundSeq without re-flushing on grab.
	pool.noteFlushed(clientA, vmidA, 13u);
	check(pool.grab(clientA, 0xaaaa0000u, 13u, g2) == rdna4vmid::Result::Ok && !g2.flush && !g2.rebind,
	      "noteFlushed keeps clean reuse without extra flush");

	// Quarantine on uncertain hardware state permanently blocks VMID until unbindAll().
	check(!pool.quarantine(clientB, vmidA), "wrong owner cannot quarantine");
	check(pool.quarantine(clientA, vmidA), "owner quarantines uncertain VMID");
	check(pool.isQuarantined(vmidA) && pool.ownerOf(vmidA) == 0u, "quarantined VMID detached from owner");
	check(pool.stats().quarantines == 1u, "quarantine counter incremented");

	// Reserve all remaining usable VMIDs except vmidA is quarantined -> pin/grab cannot reuse vmidA.
	// Use 64-bit seqnos > UINT32_MAX to verify 64-bit fence tracking.
	const uint64_t hiBase = 0x100000000ull;
	std::vector<uint32_t> grabbed;
	for (uint32_t k = 1u; k <= 13u; ++k) {
		rdna4vmid::Grant gk {};
		const uintptr_t owner = 0x3000u + k;
		const auto res = pool.grab(owner, 0x50000u + k * 0x1000u, 1u, gk);
		check(res == rdna4vmid::Result::Ok, "fill remaining unreserved/unquarantined VMIDs");
		check(gk.vmid != vmidA && gk.vmid != 8u, "quarantined/reserved VMID never granted");
		pool.noteSubmit(gk.vmid, rdna4vmid::kDomainGfx, hiBase + 100ull + k);
		grabbed.push_back(gk.vmid);
	}

	// All 13 usable slots are now in-flight (8 is reserved, vmidA is quarantined) -> Busy + starvation gate.
	check(pool.grab(clientB, 0xbbbb0000u, 1u, g) == rdna4vmid::Result::Busy, "pool reports Busy when all usable slots in flight");
	check(g.waitDomain == rdna4vmid::kDomainGfx && g.waitSeq == hiBase + 101ull, "Busy identifies oldest 64-bit pending fence");
	// Complete first fence on hiBase+101; starvation clears, next LRU steals freed slot.
	fence.completed[rdna4vmid::kDomainGfx] = hiBase + 101ull;
	check(pool.grab(clientB, 0xbbbb0000u, 1u, g) == rdna4vmid::Result::Ok && g.stolen,
	      "once waiter 64-bit fence completes, LRU idle slot is stolen cleanly");

	// resetFences() clears pending fences and starvation while preserving quarantined slots.
	pool.noteSubmit(g.vmid, rdna4vmid::kDomainGfx, hiBase + 999ull);
	pool.resetFences();
	check(pool.isQuarantined(vmidA), "resetFences preserves quarantined VMID");
	uint32_t tmpVmid = 0u;
	check(pool.forget(clientB, false, tmpVmid), "after resetFences, forget(false) sees idle slot");
	check(pool.grab(clientB, 0xbbbb0000u, 1u, g) == rdna4vmid::Result::Ok && g.vmid != vmidA,
	      "after resetFences, quarantined VMID stays excluded");

	// forget(force=false) refuses while in flight, forget(force=true) force-releases, idle forget(false) succeeds.
	uint32_t releasedVmid = 0u;
	pool.noteSubmit(g.vmid, rdna4vmid::kDomainGfx, hiBase + 500ull);
	check(!pool.forget(clientB, false, releasedVmid), "forget(false) refuses while in-flight");
	check(pool.forget(clientB, true, releasedVmid) && releasedVmid == g.vmid, "forget(true) force-releases");
	rdna4vmid::Grant gIdle {};
	check(pool.grab(clientB, 0xcccc0000u, 1u, gIdle) == rdna4vmid::Result::Ok, "re-grab after forget succeeds");
	check(pool.forget(clientB, false, releasedVmid) && releasedVmid == gIdle.vmid, "idle forget(false) succeeds");

	// unbindAll() clears quarantine after GPU reset.
	pool.unbindAll();
	check(!pool.isQuarantined(vmidA), "unbindAll clears quarantined state after reset");
}

struct SparsePtMock {
	static constexpr uint32_t kNumPts = 16u;
	uint64_t ptPa[kNumPts] {};
	uint64_t ptes[kNumPts][rdna4sparsept::kPtesPerPt] {};
	bool ptAllocated[kNumPts] {};
	uint32_t allocCalls { 0u };
	uint32_t freeCalls { 0u };
	uint32_t syncCalls { 0u };
	uint32_t failSyncAtCall { 0u }; // 1-based sync failure trigger

	static bool ensure_pt(void *c, uint32_t slot, uint64_t *outPa, bool *outNew) {
		auto *self = static_cast<SparsePtMock *>(c);
		if (slot >= kNumPts) return false;
		if (self->ptAllocated[slot]) {
			*outPa = self->ptPa[slot];
			*outNew = false;
			return true;
		}
		self->allocCalls++;
		self->ptAllocated[slot] = true;
		self->ptPa[slot] = 0x8001000000ull + static_cast<uint64_t>(slot) * 0x1000ull;
		*outPa = self->ptPa[slot];
		*outNew = true;
		return true;
	}

	static bool write_pte(void *c, uint32_t slot, uint32_t idx, uint64_t val) {
		auto *self = static_cast<SparsePtMock *>(c);
		if (slot >= kNumPts || idx >= rdna4sparsept::kPtesPerPt) return false;
		self->ptes[slot][idx] = val;
		return true;
	}

	static bool sync_pt(void *c, uint32_t slot, uint64_t ptPa) {
		auto *self = static_cast<SparsePtMock *>(c);
		if (slot >= kNumPts || ptPa != self->ptPa[slot]) return false;
		self->syncCalls++;
		return self->failSyncAtCall == 0u || self->syncCalls != self->failSyncAtCall;
	}

	static void free_pt(void *c, uint32_t slot, uint64_t ptPa) {
		auto *self = static_cast<SparsePtMock *>(c);
		if (slot < kNumPts && self->ptAllocated[slot] && self->ptPa[slot] == ptPa) {
			self->ptAllocated[slot] = false;
			self->ptPa[slot] = 0u;
			self->freeCalls++;
		}
	}

	rdna4sparsept::PtOps ops() {
		return rdna4sparsept::PtOps {
			this,
			&SparsePtMock::ensure_pt,
			&SparsePtMock::write_pte,
			&SparsePtMock::sync_pt,
			&SparsePtMock::free_pt,
		};
	}
};

void test_sparse_pt_rollback_and_range() {
	// Upfront range validation checks.
	check(!rdna4sparsept::validate_range(0x1001ull, 1u, 1024u), "unaligned VA rejected");
	check(!rdna4sparsept::validate_range(0x1000ull, 0u, 1024u), "zero pages rejected");
	check(!rdna4sparsept::validate_range(0x100000ull, 100u, 256u), "past maxPfn rejected");
	check(!rdna4sparsept::validate_range(0xfffffffffffff000ull, UINT64_MAX, UINT64_MAX), "uint64 pfn sum overflow rejected");
	check(!rdna4sparsept::validate_range(0xfffffffffffff000ull, 2u, 1ull << 52), "page count past maxPfn at 64-bit top rejected");
	check(rdna4sparsept::validate_range(0x1fe000ull, 4u, 2048u), "aligned range crossing PT boundary accepted");

	// Span crossing PT 0 (last 2 entries: 510, 511) -> PT 1 (first 2 entries: 0, 1).
	SparsePtMock mock;
	// Pre-populate PT 0 to confirm rollback frees ONLY newly allocated PT 1 while preserving PT 0.
	mock.ptAllocated[0] = true;
	mock.ptPa[0] = 0x8000fff000ull;
	mock.failSyncAtCall = 2u; // Fail the second PT transfer!

	const uint64_t rootPa = 0x8000aa0000ull;
	const uint64_t ptes[4] = { 0x10001u, 0x20001u, 0x30001u, 0x40001u };
	rdna4sparsept::TxState tx {};
	const auto rFail = rdna4sparsept::map_sparse_pages(
	    mock.ops(), rootPa, 510ull * 4096ull, 4u, 4096u, ptes, tx);

	check(!rFail.ok && rFail.syncFailed && rFail.failedSegment == 1u, "2nd PT transfer failure reported");
	check(rFail.tlbSeqBumpNeeded, "partial PT sync failure bumps TLB seq");
	check(tx.rootPa == rootPa, "rootPa preserved");
	check(mock.allocCalls == 1u && mock.freeCalls == 1u, "single PT alloc + single PT free");
	check(mock.ptAllocated[0] && !mock.ptAllocated[1], "pre-existing PT0 kept, newly allocated PT1 freed");
	check(mock.ptes[0][510] == 0u && mock.ptes[0][511] == 0u &&
	          mock.ptes[1][0] == 0u && mock.ptes[1][1] == 0u,
	      "all written PTEs cleared on rollback");

	// Idempotent second rollback guard: calling rollback again does NOT double-free.
	rdna4sparsept::rollback(mock.ops(), tx);
	check(mock.freeCalls == 1u, "duplicate rollback is a no-op (no double-free)");

	// Retry without failure succeeds cleanly and preserves new PT1 physical address.
	mock.failSyncAtCall = 0u;
	rdna4sparsept::TxState tx2 {};
	const auto rOk = rdna4sparsept::map_sparse_pages(
	    mock.ops(), rootPa, 510ull * 4096ull, 4u, 4096u, ptes, tx2);
	check(rOk.ok && tx2.segmentCount == 2u, "retry after rollback succeeds");
	check(tx2.segments[1].ptPa == 0x8001001000ull, "newly allocated PT PA preserved directly");
	check(mock.ptes[0][510] == ptes[0] && mock.ptes[1][1] == ptes[3], "PTEs populated");
}

void test_in_flight_prevents_steal() {
	FenceMock f;
	rdna4vmid::Pool pool;
	pool.init(&FenceMock::reached, &f, 0x7FFFu); // only VMID 15 usable
	rdna4vmid::Grant g {};
	check(pool.grab(1u, 0x1000u, 1u, g) == rdna4vmid::Result::Ok && g.vmid == 15u, "owner 1 grabs 15");
	pool.beginSubmit(15u);
	check(pool.grab(2u, 0x2000u, 1u, g) == rdna4vmid::Result::Busy, "inFlight blocks steal without waitSeq poison");
	pool.endSubmit(15u);
	check(pool.grab(2u, 0x2000u, 1u, g) == rdna4vmid::Result::Ok && g.vmid == 15u && g.stolen, "steal succeeds after endSubmit");
}

void test_dual_domain_gfx_and_compute_eviction() {
	FenceMock f {};
	rdna4vmid::Pool pool;
	pool.init(&FenceMock::reached, &f, 0x7FFFu); // only VMID 15 usable
	rdna4vmid::Grant g {};
	check(pool.grab(1u, 0x1000u, 1u, g) == rdna4vmid::Result::Ok && g.vmid == 15u, "owner 1 grabs VMID 15");
	pool.noteSubmit(15u, rdna4vmid::kDomainGfx, 5u);
	pool.noteSubmit(15u, rdna4vmid::kDomainCompute, 3u);
	check(!pool.idle(15u), "VMID busy while both GFX and Compute pending");
	// Retire GFX only -> still blocked by kDomainCompute!
	f.completed[rdna4vmid::kDomainGfx] = 5u;
	check(!pool.idle(15u), "VMID still busy after GFX retires while Compute seq 3 pending");
	check(pool.grab(2u, 0x2000u, 1u, g) == rdna4vmid::Result::Busy && g.waitDomain == rdna4vmid::kDomainCompute && g.waitSeq == 3u,
	      "steal blocked on kDomainCompute seq 3");
	// Retire Compute -> now idle and stealable!
	f.completed[rdna4vmid::kDomainCompute] = 3u;
	check(pool.idle(15u), "VMID idle once both GFX and Compute retire");
	check(pool.grab(2u, 0x2000u, 1u, g) == rdna4vmid::Result::Ok && g.vmid == 15u && g.stolen, "steal succeeds after Compute retires");
}

void test_mmhub_pool_is_independent() {
	using namespace rdna4vmid;
	FenceMock fence {};
	Pool gfx;
	Pool video;
	gfx.init(&FenceMock::reached, &fence, 0x1ff);
	video.init(&FenceMock::reached, &fence, kMmhubReserved);
	Grant grant {};
	check(gfx.grab(42, 0x1000, 1, grant) == Result::Ok && grant.vmid == 9,
	      "GFX starts its own pool at VMID 9");

	check(video.usableMask() == 0x7f00u && (video.usableMask() & kDcnMmhubVmidMask) == 0u,
	      "MMHUB VCN pool excludes reserved DCN HUBP VMID 15");
	bool allContexts = true;
	for (uint32_t slot = 0; slot < 7; ++slot) {
		const uintptr_t owner = 42 + slot;
		allContexts &= video.grab(owner, 0x1000 + slot * 0x1000, 1, grant) == Result::Ok &&
		               grant.vmid == 8 + slot && grant.vmid != kDcnMmhubVmid;
		video.noteSubmit(grant.vmid, kDomainVcn0 + (slot & 1), 10 + slot);
	}
	check(allContexts, "MMHUB VCN uses exactly CONTEXT8..14, leaving VMID 15 reserved for DCN HUBP");
	fence.completed[kDomainGfx] = 30;
	fence.completed[kDomainCompute] = 30;
	fence.completed[kDomainVcn1] = 10;
	check(video.grab(77, 0x20000, 1, grant) == Result::Busy && grant.waitDomain == kDomainVcn0 && grant.waitSeq == 10,
	      "GFX, compute and the other VCN instance cannot retire a pending MMHUB slot");
	fence.completed[kDomainVcn0] = 10;
	check(video.grab(77, 0x20000, 1, grant) == Result::Ok && grant.stolen && grant.vmid == 8 &&
	      grant.prevOwner == 42 && gfx.ownerOf(9) == 42,
	      "only the retired MMHUB slot is evicted and the owner's GFX binding stays live");
}

void test_mmhub_recycle_preserves_owner_when_unbind_fails() {
	using namespace rdna4vmid;
	struct Unbind {
		uint32_t programmedVmid = 8;
		bool flushConfirmed = false;
		static bool run(void *context, uint32_t vmid) {
			auto &state = *static_cast<Unbind *>(context);
			if (state.programmedVmid != vmid || !state.flushConfirmed) return false;
			state.programmedVmid = 0;
			return true;
		}
	} unbind;
	Pool video;
	video.init(nullptr, &unbind, 0xfeff, &Unbind::run);
	Grant grant {};
	if (video.grab(10, 0x1000, 1, grant) != Result::Ok) {
		check(false, "initial MMHUB binding");
		return;
	}
	check(video.grab(11, 0x2000, 1, grant) == Result::Busy &&
	      !grant.vmid && video.vmidOf(10) == 8 && !video.vmidOf(11),
	      "unconfirmed MMHUB unbind keeps the old lease visible for teardown");
	unbind.flushConfirmed = true;
	check(video.grab(11, 0x2000, 1, grant) == Result::Ok &&
	      grant.stolen && grant.prevOwner == 10 && !unbind.programmedVmid,
	      "reassignment requires the old root to be detached even if no new job is emitted");
}

void test_vcn_post_retire_flush_and_powerdown_invalidation() {
	using namespace rdna4vmid;
	FenceMock fence {};
	Pool video;
	video.init(&FenceMock::reached, &fence, kMmhubReserved);

	const uintptr_t sess = 0x4242u;
	const uint64_t rootPa = 0x8002000000ull;
	Grant g {};
	check(video.grab(sess, rootPa, 1u, g) == Result::Ok && g.vmid == 8u &&
	      g.rebind && g.flush && g.flushSeq == 1u,
	      "VCN initial submit requests rebind + flush at session.tlbSeq=1");
	video.noteSubmit(g.vmid, kDomainVcn0, 1u);

	// Before retirement (boundSeq == 0): a subsequent grab MUST still force rebind + flush!
	Grant gPreRetire {};
	check(video.grab(sess, rootPa, 1u, gPreRetire) == Result::Ok &&
	      gPreRetire.vmid == 8u && gPreRetire.rebind && gPreRetire.flush,
	      "unretired initial bind (boundSeq == 0) forces rebind + flush until flushComplete");

	// Fence retires in poll_user() -> flushComplete() advances boundSeq -> next grab is clean (0-dw eligible).
	fence.completed[kDomainVcn0] = 1u;
	check(video.flushComplete(sess, g.vmid, 1u), "post-retire flushComplete succeeds");
	Grant gClean {};
	check(video.grab(sess, rootPa, 1u, gClean) == Result::Ok &&
	      gClean.vmid == 8u && !gClean.rebind && !gClean.flush,
	      "steady-state submit after post-retire flushComplete needs neither rebind nor flush");

	// Session PTE mutation bumps tlbSeq -> grab demands flush without rebind.
	Grant gTlbBump {};
	check(video.grab(sess, rootPa, 2u, gTlbBump) == Result::Ok &&
	      gTlbBump.vmid == 8u && !gTlbBump.rebind && gTlbBump.flush && gTlbBump.flushSeq == 2u,
	      "live session.tlbSeq bump triggers VCN flush without rebind");
	check(video.flushComplete(sess, gTlbBump.vmid, 2u), "second flush retires cleanly");

	// Timeout reset path: detach_vmid routed through forget(owner, true) forces rebind + flush next time.
	uint32_t detachedVmid = 0u;
	check(video.forget(sess, true, detachedVmid) && detachedVmid == 8u && video.vmidOf(sess) == 0u,
	      "timeout detach forgets VMID from pool");
	Grant gAfterTimeout {};
	check(video.grab(sess, rootPa, 2u, gAfterTimeout) == Result::Ok &&
	      gAfterTimeout.rebind && gAfterTimeout.flush && gAfterTimeout.flushSeq == 2u,
	      "first submit after timeout detach forces rebind + flush");
	check(video.flushComplete(sess, gAfterTimeout.vmid, 2u), "rebound flush retires");

	// Idle power-down (stop_instance) calls unbindAll() -> first submit after power-up forces rebind + flush.
	video.unbindAll();
	check(video.vmidOf(sess) == 0u, "idle power-down unbindAll clears owner binding");
	Grant gAfterPowerUp {};
	check(video.grab(sess, rootPa, 2u, gAfterPowerUp) == Result::Ok &&
	      gAfterPowerUp.rebind && gAfterPowerUp.flush && gAfterPowerUp.flushSeq == 2u,
	      "first submit after VCN idle power-down forces rebind + flush");
}

void test_gfxhub_mes_symmetric_disjoint_split() {
	using namespace rdna4vmid;
	constexpr uint32_t kWsVmidBit = 1u << 8;
	FenceMock fence {};
	Pool gfx;
	gfx.init(&FenceMock::reached, &fence, kGfxhubReserved);

	const uint32_t usable = gfx.usableMask();
	check(usable == 0xFE00u, "GFXHUB dynamic app pool usable mask covers only VMIDs 9..15");
	check((usable & kMesGfxhubVmidMask) == 0u,
	      "GFXHUB dynamic app pool is disjoint from MES GFXHUB VMID mask 0x00FE");
	check((usable & kWsVmidBit) == 0u && (kMesGfxhubVmidMask & kWsVmidBit) == 0u,
	      "WindowServer VMID 8 is excluded from both app VMID pool and MES GFXHUB mask");
	check((usable & 1u) == 0u && (kMesGfxhubVmidMask & 1u) == 0u,
	      "Kernel VMID 0 is excluded from both app VMID pool and MES GFXHUB mask");
	check((usable | kMesGfxhubVmidMask | kWsVmidBit | 1u) == kAllVmidsMask,
	      "Kernel(0) + MES(1..7) + WS(8) + Apps(9..15) form exact 16-VMID partition");

	// All 7 dynamic app VMIDs (9..15) allocate distinctly; 8th concurrent active owner returns Busy.
	uint32_t seenMask = 0u;
	for (uint32_t i = 0u; i < 7u; ++i) {
		Grant g {};
		const uintptr_t owner = 0x9000u + i;
		const Result r = gfx.grab(owner, 0x100000u + i * 0x1000u, 1u, g);
		check(r == Result::Ok && g.vmid >= 9u && g.vmid <= 15u,
		      "dynamic app grab stays strictly within VMIDs 9..15");
		seenMask |= (1u << g.vmid);
		gfx.noteSubmit(g.vmid, kDomainGfx, 100u + i);
	}
	check(seenMask == 0xFE00u, "7 concurrent app owners claim all 7 dynamic VMIDs 9..15");
	Grant overflow {};
	check(gfx.grab(0x9999u, 0x200000u, 1u, overflow) == Result::Busy,
	      "8th concurrent app owner returns Busy instead of colliding with MES 1..7 or WS 8");
}

} // namespace

int main() {
	test_vmid_pool_exact_ack_and_quarantine();
	test_sparse_pt_rollback_and_range();
	test_in_flight_prevents_steal();
	test_dual_domain_gfx_and_compute_eviction();
	test_mmhub_pool_is_independent();
	test_mmhub_recycle_preserves_owner_when_unbind_fails();
	test_vcn_post_retire_flush_and_powerdown_invalidation();
	test_gfxhub_mes_symmetric_disjoint_split();
	std::printf("vmid_pool_test: %d checks, %d failed\n", gChecks, gFails);
	return gFails ? 1 : 0;
}
