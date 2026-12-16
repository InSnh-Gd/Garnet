// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host tests for MMHUB VMID 15 4-level page-table layout, PTE/PDE encoding,
// non-retry context control, and opt-in diagnostic probe gating.

#include "amd/garnet_display_vm_pure.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int gFailures = 0;

void check(bool cond, const char *what) {
    if (!cond) {
        std::printf("FAIL: %s\n", what);
        ++gFailures;
    }
}

void test_vmid15_reservation_and_optin_gate() {
    check(garnetdispvm::kDisplayVmid == 15u, "display VMID is dedicated MMHUB VMID 15");
    check((rdna4vmid::usable_mask(rdna4vmid::kMmhubReserved) & (1u << garnetdispvm::kDisplayVmid)) == 0u,
          "MMHUB VCN pool excludes display VMID 15");
    check(!garnetdispvm::probe_boot_arg_enabled(false, 1u), "probe disabled when boot-arg absent");
    check(!garnetdispvm::probe_boot_arg_enabled(true, 0u), "probe disabled when boot-arg is 0");
    check(garnetdispvm::probe_boot_arg_enabled(true, 1u), "probe enabled when boot-arg is non-zero");
}

void test_context15_cntl_non_retry() {
    const uint32_t dirty = 0xFFFFFFFFu;
    const uint32_t enabled = garnetdispvm::build_context15_cntl(dirty, 3u, 0u, true);
    check((enabled & garnetdispvm::kCtxEnableBit) != 0u, "ENABLE_CONTEXT set when enabled");
    check(((enabled & garnetdispvm::kCtxDepthMask) >> garnetdispvm::kCtxDepthShift) == 3u,
          "PAGE_TABLE_DEPTH set to 3 (4-level)");
    check(((enabled & garnetdispvm::kCtxBlockSizeMask) >> garnetdispvm::kCtxBlockSizeShift) == 0u,
          "PAGE_TABLE_BLOCK_SIZE set to 0 (9-bit / 4KiB)");
    check((enabled & garnetdispvm::kCtxRetryFaultBit) == 0u,
          "RETRY_PERMISSION_OR_INVALID_PAGE_FAULT cleared to 0 (non-retry fail-closed)");
    check((enabled & garnetdispvm::kCtxDefaultFaultBits) == garnetdispvm::kCtxDefaultFaultBits,
          "default protection fault bits remain armed");

    const uint32_t disabled = garnetdispvm::build_context15_cntl(enabled, 3u, 0u, false);
    check((disabled & garnetdispvm::kCtxEnableBit) == 0u, "ENABLE_CONTEXT cleared on teardown");
    check((disabled & garnetdispvm::kCtxRetryFaultBit) == 0u, "RETRY stays 0 on teardown");
}

void test_vram_only_pte_and_pde_bounds() {
    constexpr uint64_t kVramStart = 0x0000008000000000ULL;
    constexpr uint64_t kVramSize  = 16ULL << 30;
    uint64_t pte = 0ull;

    // Linear read-only VRAM leaf PTE
    check(garnetdispvm::build_vram_leaf_pte(kVramStart + 0x01000000ULL, kVramStart, kVramSize, false, &pte),
          "valid VRAM linear PTE");
    check((pte & garnetdispvm::kPteValid) != 0ull &&
          (pte & garnetdispvm::kPteReadable) != 0ull &&
          (pte & garnetdispvm::kPteIsPte) != 0ull &&
          (pte & garnetdispvm::kPteSystem) == 0ull &&
          (pte & garnetdispvm::kPteDccGfx12) == 0ull &&
          (pte & (1ULL << 6)) == 0ull, // NOT writable
          "linear VRAM PTE is valid, read-only, non-system, DCC=0");

    // DCC-enabled VRAM leaf PTE
    check(garnetdispvm::build_vram_leaf_pte(kVramStart + 0x02000000ULL, kVramStart, kVramSize, true, &pte),
          "valid VRAM DCC PTE");
    check((pte & garnetdispvm::kPteDccGfx12) != 0ull && (pte & garnetdispvm::kPteSystem) == 0ull,
          "DCC VRAM PTE sets bit 58 and never SYSTEM");

    // Reject unaligned, below vramStart, at/past vramEnd, or overflow
    check(!garnetdispvm::build_vram_leaf_pte(kVramStart + 0x100ULL, kVramStart, kVramSize, false, &pte),
          "reject unaligned VRAM address");
    check(!garnetdispvm::build_vram_leaf_pte(0x0000000100000000ULL, kVramStart, kVramSize, true, &pte),
          "reject host/system address below VRAM start");
    check(!garnetdispvm::build_vram_leaf_pte(kVramStart + kVramSize, kVramStart, kVramSize, true, &pte),
          "reject out-of-bounds VRAM end address");
    check(!garnetdispvm::build_pde(kVramStart + kVramSize, kVramStart, kVramSize, &pte),
          "reject out-of-bounds PDE target");
}

void test_4level_pt_build_and_walk() {
    constexpr uint64_t kVramStart = 0x0000008000000000ULL;
    constexpr uint64_t kVramSize  = 16ULL << 30;
    // 4K 32bpp framebuffer: 3840 * 2160 * 4 = 33,177,600 bytes (8100 pages -> 16 PTB pages)
    constexpr uint64_t kFbBytes   = 3840ULL * 2160ULL * 4ULL;
    constexpr uint64_t kFbMcBase  = kVramStart + (64ULL << 20);
    constexpr uint64_t kPtMcBase  = kVramStart + (128ULL << 20);

    garnetdispvm::PtLayout layout {};
    check(garnetdispvm::compute_pt_layout(kFbBytes, garnetdispvm::kMaxProbeSurfaceBytes, &layout),
          "4K surface PT layout succeeds");
    check(layout.surfacePages == 8100ULL, "4K surface covers 8100 4KiB pages");
    check(layout.ptbPages == 16ULL, "8100 pages fit in 16 PTB pages");
    check(layout.totalPtPages == 19ULL, "3 upper levels + 16 PTB pages = 19 pages");
    check(layout.totalPtBytes == 19ULL * 4096ULL, "total PT bytes = 76 KiB");

    // Reject zero or oversized surfaces (> cap)
    garnetdispvm::PtLayout bad {};
    check(!garnetdispvm::compute_pt_layout(0ull, garnetdispvm::kMaxProbeSurfaceBytes, &bad),
          "reject 0-byte surface");
    check(!garnetdispvm::compute_pt_layout(garnetdispvm::kMaxProbeSurfaceBytes + 4096ULL,
                                           garnetdispvm::kMaxProbeSurfaceBytes, &bad),
          "reject surface exceeding cap");

    // Materialize the 4-level PT in a flat host buffer and walk sample pages across PTB boundaries.
    std::vector<uint64_t> ptMem(static_cast<size_t>(layout.totalPtPages * 512ULL), 0ull);
    auto pagePtr = [&](uint64_t pageIdx) -> uint64_t * {
        return ptMem.data() + static_cast<size_t>(pageIdx * 512ULL);
    };
    auto mcToPage = [&](uint64_t mc) -> const uint64_t * {
        if (mc < kPtMcBase || mc >= kPtMcBase + layout.totalPtBytes) return nullptr;
        return pagePtr((mc - kPtMcBase) / 4096ULL);
    };

    uint32_t baseIdx[4] {};
    garnetdispvm::va_indices(layout.vaBase, baseIdx);
    check(baseIdx[0] == 0u && baseIdx[1] == 64u && baseIdx[2] == 0u && baseIdx[3] == 0u,
          "kDisplayVaBase (64 GiB) aligns cleanly to PDB1[64], PDB0[0], PTB[0]");

    uint64_t pde2 = 0ull, pde1 = 0ull;
    check(garnetdispvm::build_pde(kPtMcBase + 1ULL * 4096ULL, kVramStart, kVramSize, &pde2), "build PDE2");
    check(garnetdispvm::build_pde(kPtMcBase + 2ULL * 4096ULL, kVramStart, kVramSize, &pde1), "build PDE1");
    pagePtr(0)[baseIdx[0]] = pde2;
    pagePtr(1)[baseIdx[1]] = pde1;

    for (uint64_t k = 0ull; k < layout.ptbPages; ++k) {
        uint64_t pde0 = 0ull;
        check(garnetdispvm::build_pde(kPtMcBase + (3ULL + k) * 4096ULL, kVramStart, kVramSize, &pde0), "build PDE0");
        pagePtr(2)[baseIdx[2] + k] = pde0;
        const uint64_t firstPage = k * 512ULL;
        const uint64_t n = (layout.surfacePages - firstPage < 512ULL) ? (layout.surfacePages - firstPage) : 512ULL;
        for (uint64_t j = 0ull; j < n; ++j) {
            uint64_t pte = 0ull;
            check(garnetdispvm::build_vram_leaf_pte(kFbMcBase + (firstPage + j) * 4096ULL,
                                                    kVramStart, kVramSize, false, &pte),
                  "build leaf PTE");
            pagePtr(3ULL + k)[j] = pte;
        }
    }

    const uint64_t samplePages[] = { 0ULL, 1ULL, 511ULL, 512ULL, 4095ULL, 8099ULL };
    for (uint64_t sp : samplePages) {
        const uint64_t va = layout.vaBase + sp * 4096ULL;
        uint32_t i[4] {};
        garnetdispvm::va_indices(va, i);
        const uint64_t e2 = pagePtr(0)[i[0]];
        const uint64_t *l1 = mcToPage(e2 & garnetdispvm::kPteAddrMask);
        const uint64_t e1 = l1 ? l1[i[1]] : 0ull;
        const uint64_t *l0 = mcToPage(e1 & garnetdispvm::kPteAddrMask);
        const uint64_t e0 = l0 ? l0[i[2]] : 0ull;
        const uint64_t *pt = mcToPage(e0 & garnetdispvm::kPteAddrMask);
        const uint64_t leaf = pt ? pt[i[3]] : 0ull;
        check((e2 & 1ull) && (e1 & 1ull) && (e0 & 1ull) && (leaf & 1ull) &&
              (leaf & garnetdispvm::kPteAddrMask) == (kFbMcBase + sp * 4096ULL),
              "4-level walk translates sample framebuffer page exactly");
    }

    // One page past the surface MUST be unmapped (valid=0).
    uint32_t oobIdx[4] {};
    garnetdispvm::va_indices(layout.vaBase + layout.surfacePages * 4096ULL, oobIdx);
    const uint64_t oobLeaf = pagePtr(3ULL + oobIdx[2])[oobIdx[3]];
    check((oobLeaf & garnetdispvm::kPteValid) == 0ull, "page past surface end remains unmapped");
}

void test_dcc_boot_gate_walker_pa_and_slot_table() {
    using namespace garnetdispvm;
    // Default-ON kill-switch for garnet-dcc-scanout
    check(dcc_scanout_boot_enabled(false, 0u), "DCC scanout default-ON when boot-arg absent");
    check(dcc_scanout_boot_enabled(true, 1u), "DCC scanout ON when boot-arg=1");
    check(!dcc_scanout_boot_enabled(true, 0u), "DCC scanout OFF when garnet-dcc-scanout=0");

    // Walker PA translation with non-zero vram_base_offset
    constexpr uint64_t kVramStart = 0x0000008000000000ULL;
    constexpr uint64_t kVramSize  = 16ULL << 30;
    constexpr uint64_t kVramOff   = 0x0000000020000000ULL;
    uint64_t walkerPa = 0ull, pde = 0ull, pte = 0ull;
    check(vram_mc_to_walker_pa(kVramStart + 0x01000000ULL, kVramStart, kVramSize, kVramOff, &walkerPa) &&
          walkerPa == (kVramOff + 0x01000000ULL),
          "walker PA translates VRAM MC using vram_base_offset");
    check(build_pde_walker(kVramStart + 0x01000000ULL, kVramStart, kVramSize, kVramOff, &pde) &&
          (pde & kPteAddrMask) == (kVramOff + 0x01000000ULL) &&
          (pde & kPteValid) != 0ull && (pde & kPteSystem) == 0ull,
          "walker PDE encodes walker PA + valid without SYSTEM");
    check(build_vram_leaf_pte_walker(kVramStart + 0x02000000ULL, kVramStart, kVramSize, kVramOff, true, &pte) &&
          (pte & kPteAddrMask) == (kVramOff + 0x02000000ULL) &&
          (pte & kPteDccGfx12) != 0ull && (pte & kPteReadable) != 0ull &&
          (pte & kPteIsPte) != 0ull && (pte & kPteSystem) == 0ull && (pte & (1ULL << 6)) == 0ull,
          "walker DCC leaf PTE encodes walker PA + RO + PTE.DCC=1 + SYSTEM=0");
    // SysMem / below-VRAM rejection so VM_DCC_SYSMEM is structurally impossible
    check(!build_vram_leaf_pte_walker(0x0000000180000000ULL, kVramStart, kVramSize, kVramOff, true, &pte),
          "walker DCC leaf PTE rejects SysMem address");

    // Live DisplayVmSlotTable lifecycle: alloc, refcount hit, SysMem/OOB reject, unmap, quarantine, teardown
    DisplayVmSlotTable tbl {};
    uint32_t s0 = 0xFFu, s1 = 0xFFu, ptb = 0u;
    uint64_t va = 0ull;
    bool isNew = false;
    // Reject SysMem (below vramStart), OOB, oversized (> 128 MiB), zero token
    check(!tbl.acquire_or_alloc(0ull, kVramStart + 0x1000000ULL, 4096ULL, true,
                                kVramStart, kVramSize, &s0, &va, &ptb, &isNew),
          "slot table rejects zero boToken");
    check(!tbl.acquire_or_alloc(0xB001ull, 0x0000000180000000ULL, 4096ULL, true,
                                kVramStart, kVramSize, &s0, &va, &ptb, &isNew) &&
          tbl.sysmemRejects == 1ull,
          "slot table rejects SysMem address and increments sysmemRejects");
    check(!tbl.acquire_or_alloc(0xB001ull, kVramStart + 0x1000000ULL, kDisplayVaSlotStride + 4096ULL, true,
                                kVramStart, kVramSize, &s0, &va, &ptb, &isNew),
          "slot table rejects > 128 MiB surface");

    // Acquire BO 1 -> slot 0 (isNew=true), re-acquire -> slot 0 (isNew=false, refCount=2)
    check(tbl.acquire_or_alloc(0xB001ull, kVramStart + 0x1000000ULL, 16ULL << 20, true,
                               kVramStart, kVramSize, &s0, &va, &ptb, &isNew) &&
          isNew && s0 == 0u && va == slot_va_base(0u) && ptb == 8u,
          "first acquire allocates slot 0 (16 MiB = 8 PTB pages)");
    check(slot_pdb0_page(0u) == 0u && slot_pde0_start(0u) == 0u,
          "slot 0 maps to PDB0 page 0, PDE0 start 0");
    check(tbl.acquire_or_alloc(0xB001ull, kVramStart + 0x1000000ULL, 16ULL << 20, true,
                               kVramStart, kVramSize, &s1, &va, &ptb, &isNew) &&
          !isNew && s1 == 0u && tbl.slots[0].refCount == 2u,
          "second acquire hits slot 0 and bumps refCount=2");

    // First release decrements refCount to 1 (does NOT unmap)
    uint32_t freeIdx = 0xFFu, freePtb = 0u;
    bool needUnmap = true;
    check(tbl.release(0xB001ull, false, &freeIdx, &needUnmap, &freePtb) &&
          !needUnmap && tbl.slots[0].refCount == 1u,
          "first release keeps slot 0 mapped at refCount=1");
    // Second release triggers unmap and recycles slot 0
    check(tbl.release(0xB001ull, false, &freeIdx, &needUnmap, &freePtb) &&
          needUnmap && freeIdx == 0u && freePtb == 8u &&
          tbl.slots[0].state == DisplayVmSlotState::kFree,
          "final release frees slot 0 cleanly");

    // Leak/quarantine path never recycles slot 0 while quarantined
    check(tbl.acquire_or_alloc(0xB002ull, kVramStart + 0x2000000ULL, 8ULL << 20, true,
                               kVramStart, kVramSize, &s0, &va, &ptb, &isNew) &&
          isNew && s0 == 0u,
          "recycled slot 0 reused for BO 2");
    check(tbl.release(0xB002ull, true, &freeIdx, &needUnmap, &freePtb) &&
          !needUnmap && tbl.slots[0].state == DisplayVmSlotState::kQuarantined &&
          tbl.quarantinedCount == 1u,
          "leaked release quarantines slot 0 instead of recycling");
    check(tbl.acquire_or_alloc(0xB003ull, kVramStart + 0x3000000ULL, 8ULL << 20, true,
                               kVramStart, kVramSize, &s1, &va, &ptb, &isNew) &&
          isNew && s1 == 1u,
          "next acquire skips quarantined slot 0 and uses slot 1");

    // Abort rollback frees uncommitted slot cleanly
    tbl.abort_new_slot(1u);
    check(tbl.slots[1].state == DisplayVmSlotState::kFree && tbl.activeCount == 0u,
          "abort_new_slot cleans up uncommitted slot 1");

    // Verify slot 8 maps to PDB0 page 1, PDE0 index 0 (covering 2nd GiB)
    check(slot_pdb0_page(8u) == 1u && slot_pde0_start(8u) == 0u &&
          slot_va_base(8u) == (kDisplayVaBase + (1ULL << 30)),
          "slot 8 maps cleanly to second PDB0 page (+1 GiB)");

    // 256 KiB FRAG=6 leaf PTE alignment & tail fallback
    check(surface_uses_256k_frag(kVramStart + 0x1000000ULL, 16ULL << 20),
          "256 KiB aligned VRAM BO qualifies for FRAG=6");
    check(!surface_uses_256k_frag(kVramStart + 0x10000ULL, 16ULL << 20),
          "64 KiB aligned VRAM BO falls back to 4 KiB FRAG=0");
    check(page_uses_256k_frag(kVramStart + 0x1000000ULL, (256ULL << 10) + 4096ULL, 0ULL) &&
          !page_uses_256k_frag(kVramStart + 0x1000000ULL, (256ULL << 10) + 4096ULL, 256ULL << 10),
          "256 KiB aligned run uses FRAG=6 while trailing 4 KiB tail uses FRAG=0");
    uint64_t pte256k = 0ull;
    check(build_vram_leaf_pte_walker(kVramStart + 0x1000000ULL, kVramStart, kVramSize, kVramOff,
                                     true, &pte256k, true) &&
          ((pte256k & kPteFrag256K) == kPteFrag256K) && ((pte256k & kPteDccGfx12) != 0ull),
          "build_vram_leaf_pte_walker sets FRAG=6 (256 KiB) + PTE.DCC");

    // Cached per-BO slot lifetime: unpin keeps warm slot, re-acquire hits cache, evict_cached
    // defers while pinned and frees on final unpin, and LRU evicts oldest unpinned slot when full.
    DisplayVmSlotTable cacheTbl {};
    check(cacheTbl.acquire_or_alloc(0xC001ull, kVramStart + 0x1000000ULL, 8ULL << 20, true,
                                    kVramStart, kVramSize, &s0, &va, &ptb, &isNew) && isNew && s0 == 0u,
          "cached table allocates slot 0 for BO C001");
    check(cacheTbl.release(0xC001ull, false, &freeIdx, &needUnmap, &freePtb, /*evictOnZero=*/false) &&
          !needUnmap && cacheTbl.slots[0].state == DisplayVmSlotState::kActive && cacheTbl.slots[0].refCount == 0u,
          "cached unpin keeps slot 0 warm at refCount=0 with zero unmap");
    check(cacheTbl.acquire_or_alloc(0xC001ull, kVramStart + 0x1000000ULL, 8ULL << 20, true,
                                    kVramStart, kVramSize, &s1, &va, &ptb, &isNew) &&
          !isNew && s1 == 0u && cacheTbl.slots[0].refCount == 1u && cacheTbl.mapHits == 1ull,
          "re-acquiring cached BO hits slot 0 with zero PT rebuild");
    // Evicting while pinned defers until final unpin (zero DMA UAF).
    check(cacheTbl.evict_cached(0xC001ull, false, &freeIdx, &needUnmap, &freePtb) &&
          !needUnmap && cacheTbl.slots[0].evictPending,
          "evict_cached on pinned BO defers unmap via evictPending");
    check(cacheTbl.release(0xC001ull, false, &freeIdx, &needUnmap, &freePtb, /*evictOnZero=*/false) &&
          needUnmap && freeIdx == 0u && cacheTbl.slots[0].state == DisplayVmSlotState::kFree,
          "final unpin of evictPending BO unmaps and frees slot 0");
    // Fill all 16 slots, unpin slot 0 then slot 1, and verify LRU victim selects slot 0.
    for (uint32_t i = 0u; i < kMaxDisplayVmSlots; ++i) {
        check(cacheTbl.acquire_or_alloc(0xD000ull + i, kVramStart + (static_cast<uint64_t>(i + 1u) << 24),
                                        4ULL << 20, true, kVramStart, kVramSize, &s0, &va, &ptb, &isNew) && isNew,
              "fill cached slot table");
    }
    check(cacheTbl.release(0xD000ull, false, &freeIdx, &needUnmap, &freePtb, false) && !needUnmap,
          "unpin slot 0 first (oldest LRU)");
    check(cacheTbl.release(0xD001ull, false, &freeIdx, &needUnmap, &freePtb, false) && !needUnmap,
          "unpin slot 1 second");
    uint32_t vic = 99u, vicPtb = 0u;
    check(cacheTbl.find_evict_victim(0xE000ull, kVramStart + 0x20000000ULL, 4ULL << 20, true, &vic, &vicPtb) &&
          vic == 0u,
          "LRU eviction selects oldest unpinned slot 0");
    check(cacheTbl.consume_evict_victim(vic, false, &needUnmap, &freePtb) && needUnmap &&
          cacheTbl.slots[0].state == DisplayVmSlotState::kFree,
          "consume_evict_victim unmaps and frees victim slot 0");
}

} // namespace

int main() {
    test_vmid15_reservation_and_optin_gate();
    test_context15_cntl_non_retry();
    test_vram_only_pte_and_pde_bounds();
    test_4level_pt_build_and_walk();
    test_dcc_boot_gate_walker_pa_and_slot_table();
    if (gFailures != 0) {
        std::printf("display_vm_test: %d FAILED\n", gFailures);
        return 1;
    }
    std::printf("display_vm_test: PASS\n");
    return 0;
}
