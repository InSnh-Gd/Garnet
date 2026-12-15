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

} // namespace

int main() {
    test_vmid15_reservation_and_optin_gate();
    test_context15_cntl_non_retry();
    test_vram_only_pte_and_pde_bounds();
    test_4level_pt_build_and_walk();
    if (gFailures != 0) {
        std::printf("display_vm_test: %d FAILED\n", gFailures);
        return 1;
    }
    std::printf("display_vm_test: PASS\n");
    return 0;
}
