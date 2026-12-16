// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// ASan+UBSan host regression suite for garnet_dma_mapper_pure.h:
//   - AppleVTD / IOMapper boot policy & fail-closed kill-switch refusal
//   - 44-bit GPU / 32-bit & 64-bit HDAU segment validation & ramtop branching
//   - Contiguous + scatter-gather IOVA segment expansion & sub-page slices
//   - Persistent mapping lifecycle & GPU HUNG quarantine
//   - Concurrent multi-slot VMID 0 GART allocator + generational lazy TLB flush
//   - Global bounded LRU persistent IOVA cache + pin-in-flight + S3 eviction
//   - A/B readback telemetry & sliding-window p50/p95 latency packing

#include "amd/garnet_dma_mapper_pure.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int gPassed = 0;
int gFailed = 0;

void check(bool cond, const char *msg) {
    if (cond) {
        ++gPassed;
    } else {
        ++gFailed;
        std::fprintf(stderr, "FAIL: %s\n", msg);
    }
}

void test_mapper_policy_and_fail_closed() {
    using namespace garnet_dma;

    // 1. Default-ON with device-level IOMapper (preferred on multi-DRHD hosts).
    {
        const auto d = resolve_mapper_policy(false, 1u, true, true);
        check(d.mode == DmaMapperMode::ActiveDeviceMapper, "default-ON + device mapper selects ActiveDeviceMapper");
        check(d.iommuActive && d.domainBound && d.admitLoad && !d.useRamtop,
              "ActiveDeviceMapper sets iommuActive/domainBound/admitLoad and skips physical ramtop");
        check(!allow_physical_fallback(d.iommuActive), "active IOMMU forbids physical fallback");
    }

    // 2. Default-ON with system mapper only (single-DRHD fallback).
    {
        const auto d = resolve_mapper_policy(false, 1u, true, false);
        check(d.mode == DmaMapperMode::ActiveSystemMapper, "system mapper only selects ActiveSystemMapper");
        check(d.iommuActive && !d.domainBound && d.admitLoad && !d.useRamtop,
              "ActiveSystemMapper sets iommuActive without domainBound");
    }

    // 3. No AppleVTD (DisableIoMapper=true / VT-d off): transparent physical pass-through + EFI ramtop guard.
    {
        const auto d = resolve_mapper_policy(false, 1u, false, false);
        check(d.mode == DmaMapperMode::DisabledNoIommu, "no IOMapper selects DisabledNoIommu");
        check(!d.iommuActive && !d.domainBound && d.admitLoad && d.useRamtop,
              "DisabledNoIommu keeps EFI ramtop guard enabled");
        check(allow_physical_fallback(d.iommuActive), "inactive IOMMU allows physical path");
    }

    // 4. Emergency kill-switch garnet-iommu=0 while AppleVTD is active MUST FAIL CLOSED.
    {
        const auto dSys = resolve_mapper_policy(true, 0u, true, false);
        check(dSys.mode == DmaMapperMode::RefusedKillSwitchWithIommu, "garnet-iommu=0 + gSystem fails closed");
        check(!dSys.admitLoad && dSys.iommuActive, "fail-closed refuses load");

        const auto dDev = resolve_mapper_policy(true, 0u, false, true);
        check(dDev.mode == DmaMapperMode::RefusedKillSwitchWithIommu, "garnet-iommu=0 + device mapper fails closed");
        check(!dDev.admitLoad && dDev.domainBound, "fail-closed records device domain");

        const auto dNone = resolve_mapper_policy(true, 0u, false, false);
        check(dNone.mode == DmaMapperMode::DisabledNoIommu && dNone.admitLoad && dNone.useRamtop,
              "garnet-iommu=0 with no IOMapper present still loads with ramtop guard");
    }
}

void test_segment_validation_and_expansion() {
    using namespace garnet_dma;

    // 44-bit GPU ceiling checks.
    check(validate_dma_segment(0x0000010000000000ull, 4096ull, 4096ull, 4096ull, 44u),
          "valid 44-bit aligned IOVA passes");
    check(!validate_dma_segment(0ull, 4096ull, 4096ull, 4096ull, 44u), "zero IOVA rejected");
    check(!validate_dma_segment(kGpuDmaCeiling, 4096ull, 4096ull, 4096ull, 44u), "IOVA == 44-bit ceiling rejected");
    check(!validate_dma_segment(kGpuDmaCeiling - 4096ull, 8192ull, 8192ull, 4096ull, 44u),
          "IOVA spanning past 44-bit ceiling rejected");
    check(!validate_dma_segment(0x10001000ull + 128ull, 4096ull, 4096ull, 4096ull, 44u),
          "misaligned 4 KiB IOVA rejected");
    check(validate_dma_segment(0x00000000F0000080ull, 4096ull, 4096ull, 128ull, 32u),
          "128B-aligned 32-bit HDAU IOVA accepted");
    check(!validate_dma_segment(0x0000000100000000ull, 4096ull, 4096ull, 128ull, 32u),
          "above-4G IOVA rejected on 32-bit HDAU");
    check(validate_dma_segment(0x0000010000000080ull, 4096ull, 4096ull, 128ull, 64u),
          "64-bit HDAU accepts high IOVA");

    // Single contiguous AppleVTD IOVA covering 4 pages.
    {
        const DmaSegment segs[1] = { { 0x0000000200000000ull, 16384ull } };
        uint64_t pages[4] {};
        uint32_t count = 0u;
        const auto st = expand_segments_to_pages(segs, 1u, 16384ull, 44u, pages, 4u, &count);
        check(st == SegmentExpandStatus::Ok && count == 4u, "contiguous 4-page IOVA expands cleanly");
        check(pages[0] == 0x200000000ull && pages[3] == 0x200003000ull, "contiguous page addresses exact");
    }

    // Scatter-gather multi-segment + sub-page start offset.
    {
        const DmaSegment segs[3] = {
            { 0x0000000100001500ull, 0x0B00ull }, // tail of page 0x100001000
            { 0x0000000300008000ull, 0x2000ull }, // 2 contiguous pages
            { 0x000000050000A000ull, 0x0500ull }, // head of last page
        };
        uint64_t pages[4] {};
        uint32_t count = 0u;
        const auto st = expand_segments_to_pages(segs, 3u, 0x3000ull, 44u, pages, 4u, &count);
        check(st == SegmentExpandStatus::Ok && count == 4u, "scatter-gather sub-page slice expands to 4 pages");
        check(pages[0] == 0x100001000ull && pages[1] == 0x300008000ull &&
              pages[2] == 0x300009000ull && pages[3] == 0x50000A000ull,
              "scatter-gather page-aligned IOVAs match");
    }

    // Negative: misaligned internal segment, out-of-cap IOVA, truncation, and page overflow.
    {
        const DmaSegment badAlign[2] = {
            { 0x10000000ull, 4096ull },
            { 0x20000100ull, 4096ull },
        };
        uint64_t pages[4] {};
        uint32_t count = 0u;
        check(expand_segments_to_pages(badAlign, 2u, 8192ull, 44u, pages, 4u, &count) ==
              SegmentExpandStatus::Misaligned, "misaligned internal segment rejected");

        const DmaSegment badCap[1] = { { kGpuDmaCeiling + 4096ull, 4096ull } };
        check(expand_segments_to_pages(badCap, 1u, 4096ull, 44u, pages, 4u, &count) ==
              SegmentExpandStatus::AddressOutOfCap, "out-of-44bit segment rejected");

        const DmaSegment truncSeg[1] = { { 0x10000000ull, 4096ull } };
        check(expand_segments_to_pages(truncSeg, 1u, 8192ull, 44u, pages, 4u, &count) ==
              SegmentExpandStatus::Truncated, "truncated segment list rejected");

        const DmaSegment bigSeg[1] = { { 0x10000000ull, 32768ull } };
        check(expand_segments_to_pages(bigSeg, 1u, 32768ull, 44u, pages, 4u, &count) ==
              SegmentExpandStatus::OverflowPages, "page capacity overflow rejected");
    }
}

void test_mapping_lifecycle_and_quarantine() {
    using namespace garnet_dma;

    MappingStateTracker m {};
    check(m.begin_prepare(4096ull, 1ull, true), "initial prepare succeeds");
    check(!m.begin_prepare(4096ull, 1ull, true), "double prepare refused");
    check(m.is_live_for_epoch(1ull) && !m.is_live_for_epoch(2ull), "epoch check detects S3 invalidation");
    check(m.complete_normal(), "normal complete succeeds");
    check(!m.complete_normal(), "double complete refused");

    // GPU HUNG quarantine path.
    check(m.begin_prepare(8192ull, 2ull, true), "re-prepare after complete succeeds");
    check(m.quarantine_on_hang(), "hang quarantine transitions Prepared -> Quarantined");
    check(!m.complete_normal(), "quarantined mapping cannot be completed normally");
    check(!m.begin_prepare(4096ull, 2ull, true), "quarantined mapping cannot be reused");
}

void test_multislot_gart_allocator_and_lazy_tlb() {
    using namespace garnet_dma;

    GartSlotAllocator alloc {};
    const uint64_t arenaBase = 0x8400000000ull + (64ull << 20);
    check(alloc.init(arenaBase, 4u, kGartPagingSlotBytes), "4-slot GART allocator init succeeds");

    // 1. Concurrent acquisition of virgin slots before any TLB flush MUST flush
    //    so speculative/dummy PTEs cannot survive first use.
    GartSlotAcquire a[4] {};
    for (uint32_t i = 0u; i < 4u; ++i) {
        a[i] = alloc.acquire(0x1000ull + i, 0x2000ull + i, 0ull, 16u, true);
        check(a[i].ok && !a[i].warmHit && a[i].needTlbFlush,
              "first acquisition of virgin GART slot requests VMID 0 TLB flush");
    }
    check(alloc.in_use_count() == 4u, "4 slots concurrently in use");

    // Complete TLB flush on slot 0 so it transitions clean & warm.
    alloc.note_tlb_flushed(a[0].slotIndex);

    // 5th concurrent acquisition returns ok=false (all slots busy).
    const auto busy = alloc.acquire(0x9999ull, 0x8888ull, 0ull, 1u, true);
    check(!busy.ok, "exhausted GART slots fail closed cleanly");

    // 2. Release slot 0 warm (persistent IOVA cached) and slots 1..3 non-warm (dirty).
    alloc.release(a[0].slotIndex, /*keepWarm=*/true);
    alloc.release(a[1].slotIndex, /*keepWarm=*/false);
    alloc.release(a[2].slotIndex, /*keepWarm=*/false);
    alloc.release(a[3].slotIndex, /*keepWarm=*/false);

    // 3. Re-acquire same BO/MD/slice on slot 0 -> warm hit (0 PTE writes, 0 TLB flushes!).
    const auto warm = alloc.acquire(0x1000ull, 0x2000ull, 0ull, 16u, true);
    check(warm.ok && warm.warmHit && !warm.needTlbFlush && warm.slotIndex == a[0].slotIndex,
          "hot surface hits warm GART slot with 0 PTE writes and 0 TLB flushes");
    alloc.release(warm.slotIndex, true);

    // 4. Reclaim dirty slot 1 -> requires 1 TLB flush; note_tlb_flushed() batch-cleans dirty slots 2 & 3!
    const auto dirtyReclaim = alloc.acquire(0x5001ull, 0x6001ull, 0ull, 8u, false);
    check(dirtyReclaim.ok && !dirtyReclaim.warmHit && dirtyReclaim.needTlbFlush,
          "reclaiming dirty GART slot requires 1 TLB flush");
    alloc.note_tlb_flushed(dirtyReclaim.slotIndex);

    const auto batchCleaned = alloc.acquire(0x5002ull, 0x6002ull, 0ull, 8u, false);
    check(batchCleaned.ok && !batchCleaned.warmHit && !batchCleaned.needTlbFlush,
          "peer dirty slot cleaned by prior generational TLB flush skips redundant flush");
    alloc.release(dirtyReclaim.slotIndex, false);
    alloc.release(batchCleaned.slotIndex, false);

    // 5. Key invalidation clears warm hit.
    alloc.invalidate_key(0x1000ull);
    const auto afterInv = alloc.acquire(0x1000ull, 0x2000ull, 0ull, 16u, true);
    check(afterInv.ok && !afterInv.warmHit, "invalidate_key prevents stale warm slot reuse");
    alloc.release(afterInv.slotIndex, true);

    // 5b. In-flight invalidate_key while inUse == true + peer TLB flush + release(keepWarm=true):
    //     released slot MUST remain dirty at current tlbGen so next acquire forces VMID 0 TLB flush.
    {
        GartSlotAllocator raceAlloc {};
        check(raceAlloc.init(arenaBase, 2u, kGartPagingSlotBytes), "2-slot race allocator init");
        // Acquire slot 0 (virgin -> flush) and slot 1 (post-flush virgin -> Step 2, needTlbFlush=false).
        const auto s0 = raceAlloc.acquire(0xA001ull, 0xB001ull, 0ull, 8u, true);
        check(s0.ok && s0.needTlbFlush, "race slot 0 initial acquire flushes");
        raceAlloc.note_tlb_flushed(s0.slotIndex);
        raceAlloc.release(s0.slotIndex, false); // slot 0 dirty

        const auto s1 = raceAlloc.acquire(0xA002ull, 0xB002ull, 0ull, 8u, true);
        check(s1.ok && !s1.warmHit && !s1.needTlbFlush && s1.slotIndex != s0.slotIndex,
              "race slot 1 acquires via Step 2 after peer flush");

        // Evict/invalidate slot 1's key while SDMA is still in flight (inUse == true).
        raceAlloc.invalidate_key(0xA002ull);

        // Concurrently, slot 0 is reclaimed and flushed, advancing tlbGen while slot 1 is still inUse.
        const auto s0b = raceAlloc.acquire(0xA003ull, 0xB003ull, 0ull, 8u, true);
        check(s0b.ok && s0b.needTlbFlush && s0b.slotIndex == s0.slotIndex,
              "reclaiming dirty slot 0 flushes and advances tlbGen");
        raceAlloc.note_tlb_flushed(s0b.slotIndex);

        // Slot 1 finishes SDMA and releases with caller's stale keepWarm=true.
        raceAlloc.release(s1.slotIndex, /*keepWarm=*/true);

        // Next acquire on slot 1 (slot 0 is still busy) MUST force a VMID 0 TLB flush!
        const auto s1Next = raceAlloc.acquire(0xA004ull, 0xB004ull, 0ull, 8u, true);
        check(s1Next.ok && !s1Next.warmHit && s1Next.slotIndex == s1.slotIndex && s1Next.needTlbFlush,
              "in-flight invalidate_key + release(keepWarm=true) forces VMID 0 TLB flush on reuse");
        raceAlloc.note_tlb_flushed(s1Next.slotIndex);
        raceAlloc.release(s1Next.slotIndex, false);
        raceAlloc.release(s0b.slotIndex, false);

        // 5c. Failed TLB flush on Step 2 (needTlbFlush=true released without note_tlb_flushed):
        //     slot MUST NOT become a warm hit or skip flush on the next acquire.
        GartSlotAllocator failAlloc {};
        check(failAlloc.init(arenaBase, 1u, kGartPagingSlotBytes), "1-slot fail-flush allocator init");
        const auto f0 = failAlloc.acquire(0xC001ull, 0xD001ull, 0ull, 8u, true);
        check(f0.ok && f0.needTlbFlush, "virgin 1-slot acquire requests flush");
        // Simulate gmc_flush_gpu_tlb_awake error: release without note_tlb_flushed.
        failAlloc.release(f0.slotIndex, /*keepWarm=*/true);
        const auto f1 = failAlloc.acquire(0xC001ull, 0xD001ull, 0ull, 8u, true);
        check(f1.ok && !f1.warmHit && f1.needTlbFlush,
              "unflushed Step-2 slot never becomes warm-clean and retries TLB flush");
        failAlloc.note_tlb_flushed(f1.slotIndex);
        failAlloc.release(f1.slotIndex, true);
    }

    // 6. Hardware dummy-PTE claim/clear protocol, busy-slot exclusion, shrink prevHwPages, and failure fallback.
    {
        GartSlotAllocator clr {};
        check(clr.init(arenaBase, 2u, kGartPagingSlotBytes), "2-slot clear-protocol allocator init");

        // Populate slot 0 (bo=0x1111, md=0x2222, 64 pages) warm, and slot 1 (bo=0, md=0x3333, 32 pages) transient.
        const auto s0 = clr.acquire(0x1111ull, 0x2222ull, 0ull, 64u, true);
        check(s0.ok && s0.prevHwPages == 0u, "initial slot 0 has prevHwPages==0");
        clr.note_tlb_flushed(s0.slotIndex);
        clr.release(s0.slotIndex, /*keepWarm=*/true);

        const auto s1 = clr.acquire(0ull, 0x3333ull, 0ull, 32u, false);
        check(s1.ok && s1.slotIndex != s0.slotIndex && !s1.needTlbFlush, "slot 1 acquires clean");
        clr.release(s1.slotIndex, /*keepWarm=*/false); // non-warm, but hwMdKey/hwPages still tracked

        // Claim slot 0 for eviction: must pin inUse=true so concurrent acquire() cannot race on slot 0.
        GartClearSlot claimed[4] {};
        bool hadBusy = false;
        const uint32_t n0 = clr.claim_slots_for_key(0x1111ull, 0x2222ull, claimed, 4u, &hadBusy);
        check(n0 == 1u && !hadBusy && claimed[0].slotIndex == s0.slotIndex && claimed[0].pages == 64u,
              "claim_slots_for_key claims warm slot with exact hwPages");
        check(clr.in_use_count() == 1u, "claimed slot is pinned inUse during hardware dummy-PTE write");

        // Concurrent acquire() must skip claimed slot 0 and pick slot 1 instead!
        const auto race = clr.acquire(0x4444ull, 0x5555ull, 0ull, 16u, true);
        check(race.ok && race.slotIndex == s1.slotIndex && race.prevHwPages == 32u,
              "concurrent acquire skips claimed slot and reports prevHwPages=32 on shrink");

        // While race (on slot 1) is overwriting md=0x3333 -> 0x5555 before flush, claiming 0x3333 sees hadBusy!
        bool busyTransient = false;
        const uint32_t nBusy = clr.claim_slots_for_key(0ull, 0x3333ull, claimed + 1u, 3u, &busyTransient);
        check(nBusy == 0u && busyTransient,
              "claiming retiring key while overwrite/flush is in flight reports hadBusy");

        // Once race finishes TLB flush, retiringKey is cleared and hwPages shrinks to 16.
        clr.note_tlb_flushed(race.slotIndex);
        busyTransient = false;
        const uint32_t nAfterFlush = clr.claim_slots_for_key(0ull, 0x3333ull, claimed + 1u, 3u, &busyTransient);
        check(nAfterFlush == 0u && !busyTransient && clr.slots[race.slotIndex].hwPages == 16u,
              "note_tlb_flushed clears retiringKey and shrinks hwPages to nPages");
        clr.release(race.slotIndex, true);

        // Complete dummy-PTE clear on slot 0 with flushSucceeded=true -> releases clean, next fill flushes once.
        const uint64_t genBefore = clr.tlbGen;
        clr.finish_cleared_slots(claimed, n0, /*flushSucceeded=*/true);
        check(clr.tlbGen == genBefore + 1ull && clr.in_use_count() == 0u &&
              clr.slots[s0.slotIndex].hwPages == 0u && !clr.slots[s0.slotIndex].dirty,
              "finish_cleared_slots(true) advances tlbGen and clears hwPages");
        const auto reuse0 = clr.acquire(0x6666ull, 0x7777ull, 0ull, 12u, true);
        check(reuse0.ok && reuse0.slotIndex == s0.slotIndex && !reuse0.warmHit &&
              reuse0.needTlbFlush && reuse0.prevHwPages == 0u,
              "first fill of dummy-cleared slot requests single VMID 0 TLB flush");
        clr.note_tlb_flushed(reuse0.slotIndex);
        clr.release(reuse0.slotIndex, true);

        // Failed TLB flush path: finish_cleared_slots(false) keeps slot dirty with hwPages preserved.
        hadBusy = false;
        const uint32_t nFail = clr.claim_slots_for_key(0x6666ull, 0x7777ull, claimed, 4u, &hadBusy);
        check(nFail == 1u && !hadBusy && claimed[0].pages == 12u, "re-claim slot 0 for fail-flush test");
        clr.finish_cleared_slots(claimed, nFail, /*flushSucceeded=*/false);
        check(clr.in_use_count() == 0u && clr.slots[s0.slotIndex].dirty &&
              clr.slots[s0.slotIndex].hwPages == 12u,
              "finish_cleared_slots(false) keeps slot dirty and preserves hwPages for future overwrite");
    }

    // 7. S3 reset bumps s3Epoch, clears all warm slots, and forces TLB flush on first post-S3 use.
    const uint64_t prevEpoch = alloc.s3Epoch;
    alloc.reset_for_s3();
    check(alloc.s3Epoch == prevEpoch + 1ull && alloc.in_use_count() == 0u,
          "reset_for_s3 advances epoch and clears active/warm slots");
    const auto postS3First = alloc.acquire(0x7001ull, 0x8001ull, 0ull, 8u, true);
    check(postS3First.ok && !postS3First.warmHit && postS3First.needTlbFlush,
          "first post-S3 GART slot fill forces VMID 0 TLB flush over dummy PTEs");
    alloc.note_tlb_flushed(postS3First.slotIndex);
    const auto postS3Second = alloc.acquire(0x7002ull, 0x8002ull, 0ull, 8u, true);
    check(postS3Second.ok && !postS3Second.warmHit && !postS3Second.needTlbFlush,
          "subsequent untouched post-S3 slot reuses generational TLB flush");
    alloc.release(postS3First.slotIndex, false);
    alloc.release(postS3Second.slotIndex, false);

    // 8. IOMapper::gSystem pending-sentinel guard (kNoMapper=0, kUnknown=1, kHasMapper=2).
    check(!system_mapper_is_pending_sentinel(0u) && !system_mapper_ptr_valid(0u),
          "null gSystem is settled and not a live mapper");
    check(system_mapper_is_pending_sentinel(1u) && !system_mapper_ptr_valid(1u),
          "kUnknown(1) sentinel detected and never dereferenced");
    check(system_mapper_is_pending_sentinel(2u) && !system_mapper_ptr_valid(2u),
          "kHasMapper(2) sentinel detected and never dereferenced");
    check(system_mapper_is_pending_sentinel(3u) && !system_mapper_ptr_valid(3u),
          "kWaitMask(3) sentinel detected and never dereferenced");
    check(!system_mapper_is_pending_sentinel(static_cast<uintptr_t>(0xffffff8012345600ull)) &&
          system_mapper_ptr_valid(static_cast<uintptr_t>(0xffffff8012345600ull)),
          "aligned kernel IOMapper pointer recognized as valid");
}

void test_bounded_lru_iova_cache_and_s3_eviction() {
    using namespace garnet_dma;

    LruIovaCache cache {};
    cache.init(16384ull); // Tight 16 KiB cap for deterministic LRU eviction testing.

    int rec1 = 1, rec2 = 2, rec3 = 3, rec4 = 4;
    void *evicted[8] {};
    uint32_t nEv = 0u;

    // Insert rec1 (8 KiB) and rec2 (8 KiB) -> fills 16 KiB cap.
    const uint32_t idx1 = cache.insert_and_pin(101ull, 201ull, 8192ull, &rec1, evicted, 8u, &nEv);
    check(idx1 < kLruIovaMaxEntries && nEv == 0u && cache.usedBytes == 8192ull, "insert rec1 succeeds");
    const uint32_t idx2 = cache.insert_and_pin(102ull, 202ull, 8192ull, &rec2, evicted, 8u, &nEv);
    check(idx2 < kLruIovaMaxEntries && nEv == 0u && cache.usedBytes == 16384ull, "insert rec2 fills byte cap");

    // While both are pinned in flight, inserting rec3 (8 KiB) MUST fail closed (cannot evict pinned!).
    const uint32_t idxBlocked = cache.insert_and_pin(103ull, 203ull, 8192ull, &rec3, evicted, 8u, &nEv);
    check(idxBlocked == kLruIovaMaxEntries && nEv == 0u, "pinned entries cannot be evicted in flight");

    // Unpin both, touch rec1 so rec2 becomes LRU victim, then insert rec3 -> evicts rec2!
    void *lateEv = nullptr;
    check(!cache.unpin(idx1, &lateEv) && lateEv == nullptr, "unpin idx1 normal");
    check(!cache.unpin(idx2, &lateEv) && lateEv == nullptr, "unpin idx2 normal");

    void *hitPayload = nullptr;
    const uint32_t hitIdx = cache.lookup_and_pin(101ull, 201ull, 8192ull, &hitPayload);
    check(hitIdx == idx1 && hitPayload == &rec1 && cache.hits == 1ull, "lookup_and_pin hits rec1 and updates MRU");
    check(!cache.unpin(hitIdx, &lateEv), "unpin rec1 after MRU touch");

    const uint32_t idx3 = cache.insert_and_pin(103ull, 203ull, 8192ull, &rec3, evicted, 8u, &nEv);
    check(idx3 < kLruIovaMaxEntries && nEv == 1u && evicted[0] == &rec2 && cache.usedBytes == 16384ull,
          "LRU eviction extracts oldest unpinned victim (rec2) outside locks");

    // Oversized allocation (> maxBytes) is cleanly rejected for caching (caller uses transient path).
    const uint32_t idxBig = cache.insert_and_pin(104ull, 204ull, 32768ull, &rec4, evicted, 8u, &nEv);
    check(idxBig == kLruIovaMaxEntries, "allocation exceeding maxBytes uses transient uncached path");

    // S3 eviction while rec3 is pinned: evicts unpinned rec1 immediately and marks rec3 pendingEvict.
    const uint64_t prevEpoch = cache.s3Epoch;
    const uint32_t s3Ev = cache.evict_all_for_s3(evicted, 8u);
    check(cache.s3Epoch == prevEpoch + 1ull && s3Ev == 1u && evicted[0] == &rec1,
          "S3 eviction bumps epoch and immediately extracts unpinned entries");

    // Lookup of rec3 after S3 epoch bump MUST miss!
    check(cache.lookup_and_pin(103ull, 203ull, 8192ull, &hitPayload) == kLruIovaMaxEntries,
          "stale pre-S3 entry cannot be hit after S3 epoch bump");

    // Unpinning rec3 now drains its pendingEvict payload cleanly so zero leaks remain.
    check(cache.unpin(idx3, &lateEv) && lateEv == &rec3 && cache.entryCount == 0u && cache.usedBytes == 0ull,
          "unpinning S3-evicted in-flight entry extracts payload and reaches 0 bytes");

    // Overflow / small-evictedCap leak regression across insert_and_pin, invalidate_bo, and evict_all_for_s3.
    {
        LruIovaCache capCache {};
        capCache.init(65536ull);
        int payloads[5] = { 10, 20, 30, 40, 50 };
        void *smallEv[1] {};
        uint32_t cnt = 0u;

        // Seed 2 unpinned entries with the same boKey=900 (simulating resized/replaced MDs
        // after an earlier pinned duplicate was unpinned, or direct entries).
        const uint32_t a0 = capCache.insert_and_pin(900ull, 1001ull, 4096ull, &payloads[0], smallEv, 1u, &cnt);
        check(a0 < kLruIovaMaxEntries && cnt == 0u, "seed bo=900 #0");
        // Insert a second entry for bo=900 while #0 is pinned -> #0 becomes pendingEvict, #1 inserted.
        const uint32_t a1 = capCache.insert_and_pin(900ull, 1002ull, 4096ull, &payloads[1], smallEv, 1u, &cnt);
        check(a1 < kLruIovaMaxEntries && cnt == 0u, "seed bo=900 #1 while #0 pinned");
        // Insert a third entry for bo=900 while #0 and #1 are pinned -> both pendingEvict.
        const uint32_t a2 = capCache.insert_and_pin(900ull, 1003ull, 4096ull, &payloads[2], smallEv, 1u, &cnt);
        check(a2 < kLruIovaMaxEntries && cnt == 0u, "seed bo=900 #2 while #0/#1 pinned");
        // Unpin #0 and #1 -> both extract via unpin; re-seed 3 distinct BOs and test cap=1 drain.
        void *u0 = nullptr, *u1 = nullptr, *u2 = nullptr;
        check(capCache.unpin(a0, &u0) && u0 == &payloads[0], "unpin pending #0");
        check(capCache.unpin(a1, &u1) && u1 == &payloads[1], "unpin pending #1");
        check(!capCache.unpin(a2, &u2) && u2 == nullptr, "unpin live #2");

        // Now insert bo=900 with evictedCap=0 (or nullptr) -> MUST NOT drop payloads[2]!
        const uint32_t a3 = capCache.insert_and_pin(900ull, 1004ull, 4096ull, &payloads[3], smallEv, 0u, &cnt);
        check(a3 < kLruIovaMaxEntries && cnt == 0u && capCache.entryCount == 2u && capCache.usedBytes == 8192ull,
              "insert_and_pin with evictedCap=0 preserves stale duplicate payload instead of leaking");
        // Stale duplicate must not be hit by lookup_and_pin.
        void *missP = nullptr;
        check(capCache.lookup_and_pin(900ull, 1003ull, 4096ull, &missP) == kLruIovaMaxEntries,
              "overflow stale duplicate marked pendingEvict cannot be hit");
        check(!capCache.unpin(a3, &u2), "unpin #3");

        // invalidate_bo with cap=1 drains 2 matching entries across 2 calls with ZERO payload loss!
        void *inv1[1] {};
        void *inv2[1] {};
        void *inv3[1] {};
        const uint32_t nInv1 = capCache.invalidate_bo(900ull, inv1, 1u);
        const uint32_t nInv2 = capCache.invalidate_bo(900ull, inv2, 1u);
        const uint32_t nInv3 = capCache.invalidate_bo(900ull, inv3, 1u);
        check(nInv1 == 1u && nInv2 == 1u && nInv3 == 0u &&
              ((inv1[0] == &payloads[2] && inv2[0] == &payloads[3]) ||
               (inv1[0] == &payloads[3] && inv2[0] == &payloads[2])) &&
              capCache.entryCount == 0u && capCache.usedBytes == 0ull,
              "invalidate_bo with small cap drains all matching payloads across calls without leaks");

        // evict_all_for_s3(nullptr, 0, true) bumps epoch without dropping payloads;
        // subsequent cap=1 batches recover every payload cleanly.
        const uint32_t b0 = capCache.insert_and_pin(901ull, 2001ull, 4096ull, &payloads[0], smallEv, 1u, &cnt);
        const uint32_t b1 = capCache.insert_and_pin(902ull, 2002ull, 4096ull, &payloads[1], smallEv, 1u, &cnt);
        check(!capCache.unpin(b0, &u0) && !capCache.unpin(b1, &u1), "unpin b0/b1");
        const uint64_t ep0 = capCache.s3Epoch;
        check(capCache.evict_all_for_s3(nullptr, 0u, true) == 0u &&
              capCache.s3Epoch == ep0 + 1ull && capCache.entryCount == 2u,
              "evict_all_for_s3(nullptr, 0) bumps epoch and preserves entries");
        const uint32_t s3a = capCache.evict_all_for_s3(inv1, 1u, false);
        const uint32_t s3b = capCache.evict_all_for_s3(inv2, 1u, false);
        const uint32_t s3c = capCache.evict_all_for_s3(inv3, 1u, false);
        check(s3a == 1u && s3b == 1u && s3c == 0u &&
              capCache.s3Epoch == ep0 + 1ull &&
              ((inv1[0] == &payloads[0] && inv2[0] == &payloads[1]) ||
               (inv1[0] == &payloads[1] && inv2[0] == &payloads[0])) &&
              capCache.entryCount == 0u && capCache.usedBytes == 0ull,
              "batched evict_all_for_s3 drains all payloads with zero leaks");
    }
}

void test_telemetry_quantiles_and_dmastat_packing() {
    using namespace garnet_dma;

    LatencyWindow win {};
    for (uint32_t i = 1u; i <= 12288u; ++i) {
        // Last 256 samples are 1000..1255 ns (cyclic mod 256 -> deterministic p50 & p95).
        win.record(1000ull + (i % 256u));
    }
    uint64_t p50 = 0ull, p95 = 0ull;
    win.quantiles(&p50, &p95);
    check(win.ops == 12288ull && win.count == kLatencySampleCap, "latency window tracks 12,288 ops");
    check(p50 >= 1126ull && p50 <= 1128ull, "p50 quantile accurate");
    check(p95 >= 1241ull && p95 <= 1244ull, "p95 quantile accurate");

    DmaTelemetrySnapshot st {};
    st.dmaMapperActive     = 1u;
    st.iommuDomainBound    = 1u;
    st.iommuMode           = static_cast<uint32_t>(DmaMapperMode::ActiveDeviceMapper);
    st.s3Epoch             = 3u;
    st.activeMappings      = 42ull;
    st.activeMappedBytes   = 64ull << 20;
    st.quarantinedMappings = 0ull;
    st.readbackCount       = 12288ull;
    st.readbackFail        = 0ull;
    st.directIovaCount     = 12288ull;
    st.bounceFallbackCount = 0ull;
    st.sdmaCopyNsTotal     = 123456789ull;
    st.sdmaCopyP50Ns       = p50;
    st.sdmaCopyP95Ns       = p95;
    st.tlbFlushCount       = 1ull;
    st.tlbFlushSkipped     = 12287ull;
    st.lruHits             = 12287ull;
    st.lruMisses           = 1ull;
    st.lruCachedBytes      = 4096ull;
    st.lruCachedEntries    = 1u;
    st.gartSlotsTotal      = 32u;
    st.gartSlotsInUse      = 2u;

    uint64_t out[8] {};
    check(pack_dmastat_page(st, 0ull, out), "pack page 0 succeeds");
    check((out[0] & 1ull) == 1ull && ((out[0] >> 1) & 1ull) == 1ull &&
          ((out[0] >> 8) & 0xFFull) == 2ull && out[2] == 12288ull && out[4] == 12288ull &&
          out[5] == 0ull && out[6] == 1ull && out[7] == 0ull,
          "page 0 bit-packing exact");
    check(pack_dmastat_page(st, 1ull, out) && out[0] == 123456789ull &&
          out[1] == p50 && out[2] == p95 && out[6] == 12287ull && out[7] == 3ull,
          "page 1 bit-packing exact");
    check(pack_dmastat_page(st, 2ull, out) && out[0] == 12287ull && out[1] == 1ull &&
          (out[4] & 0xFFFFull) == 1ull && ((out[4] >> 16) & 0xFFFFull) == 32ull &&
          ((out[4] >> 32) & 0xFFFFull) == 2ull && out[5] == (64ull << 20),
          "page 2 bit-packing exact");
    check(!pack_dmastat_page(st, 3ull, out), "invalid dmastat page rejected");
}

} // namespace

int main() {
    test_mapper_policy_and_fail_closed();
    test_segment_validation_and_expansion();
    test_mapping_lifecycle_and_quarantine();
    test_multislot_gart_allocator_and_lazy_tlb();
    test_bounded_lru_iova_cache_and_s3_eviction();
    test_telemetry_quantiles_and_dmastat_packing();
    std::printf("garnet_dma_mapper_pure_test: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed == 0 ? 0 : 1;
}
