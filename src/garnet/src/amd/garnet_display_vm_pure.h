// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure 4-level GFX12 MMHUB VMID 15 page-table layout, PTE/PDE encoding,
// and context-control helpers for DCN HUBP GPUVM scanout and diagnostics.

#pragma once

#include <stdint.h>

#include "garnet_boot_default_pure.h"
#include "rdna4_vmid_pool.h"

namespace garnetdispvm {

constexpr uint32_t kDisplayVmid           = rdna4vmid::kDcnMmhubVmid; // 15
constexpr uint64_t kPageSize              = 4096ULL;
constexpr uint64_t kPageMask              = kPageSize - 1ULL;
constexpr uint64_t kEntriesPerPage        = 512ULL;
constexpr uint64_t kPdb0SpanBytes         = kEntriesPerPage * kEntriesPerPage * kPageSize; // 1 GiB
constexpr uint64_t kDisplayVaBase         = 0x0000001000000000ULL; // 64 GiB canonical 48-bit VA
constexpr uint64_t kMaxProbeSurfaceBytes  = 128ULL << 20;          // 128 MiB cap (64 PTB pages)
constexpr uint64_t kDisplayVaSlotStride   = 128ULL << 20;          // 128 MiB per active scanout slot (64 PDE0 entries)
constexpr uint32_t kMaxDisplayVmSlots     = 16u;                   // 16 slots x 128 MiB = 2 GiB (2 PDB0 pages)
constexpr uint32_t kDisplayVmPdb0Pages    = 2u;
constexpr uint32_t kDisplayVmRootPages    = 2u + kDisplayVmPdb0Pages; // PDB2 + PDB1 + 2x PDB0 = 4 pages (16 KiB)
constexpr uint32_t kDisplayVmPde0PerSlot  = 64u;                   // 64 x 2 MiB = 128 MiB

// GFX12 leaf PTE & PDE bits (matching amdgpu_ip.h / tools/emu/rdna4/rdna4_gmc_iommu.h).
constexpr uint64_t kPteValid              = (1ULL << 0);
constexpr uint64_t kPteSystem             = (1ULL << 1);
constexpr uint64_t kPteReadable           = (1ULL << 5);
constexpr uint64_t kPteDccGfx12           = (1ULL << 58);
constexpr uint64_t kPteIsPte              = (1ULL << 63);
constexpr uint64_t kPteAddrMask           = 0x0000FFFFFFFFF000ULL;

// MMVM_CONTEXT15_CNTL bitfields (matching amdgpu_field_defs.h).
constexpr uint32_t kCtxEnableBit          = (1u << 0);
constexpr uint32_t kCtxDepthShift         = 1u;
constexpr uint32_t kCtxDepthMask          = 0x00000006u;
constexpr uint32_t kCtxBlockSizeShift     = 4u;
constexpr uint32_t kCtxBlockSizeMask      = 0x000000F0u;
constexpr uint32_t kCtxRetryFaultBit      = (1u << 8);
constexpr uint32_t kCtxDefaultFaultBits   =
    (1u << 11) | // RANGE_PROTECTION_FAULT_ENABLE_DEFAULT
    (1u << 13) | // DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT
    (1u << 15) | // PDE0_PROTECTION_FAULT_ENABLE_DEFAULT
    (1u << 17) | // VALID_PROTECTION_FAULT_ENABLE_DEFAULT
    (1u << 19) | // READ_PROTECTION_FAULT_ENABLE_DEFAULT
    (1u << 21) | // WRITE_PROTECTION_FAULT_ENABLE_DEFAULT
    (1u << 23);  // EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT

struct PtLayout {
    uint64_t surfacePages = 0; // 4 KiB pages covered by the surface
    uint64_t ptbPages     = 0; // Leaf PTB pages (ceil(surfacePages / 512))
    uint64_t totalPtPages = 0; // 3 upper levels (PDB2, PDB1, PDB0) + ptbPages
    uint64_t totalPtBytes = 0; // totalPtPages * 4096
    uint64_t vaBase       = 0; // Base GPU VA (aligned to 1 GiB)
    uint64_t vaEndPfn     = 0; // Inclusive end PFN for MMVM_CONTEXT15_PAGE_TABLE_END_ADDR
};

inline bool probe_boot_arg_enabled(bool present, uint32_t value) {
    return present && value != 0u;
}

// Default-ON unless garnet-dcc-scanout=0 is passed on boot-args.
constexpr bool dcc_scanout_boot_enabled(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}

constexpr uint64_t slot_va_base(uint32_t slotIdx) {
    return kDisplayVaBase + static_cast<uint64_t>(slotIdx) * kDisplayVaSlotStride;
}

constexpr uint32_t slot_pdb0_page(uint32_t slotIdx) {
    return slotIdx / 8u;
}

constexpr uint32_t slot_pde0_start(uint32_t slotIdx) {
    return (slotIdx % 8u) * kDisplayVmPde0PerSlot;
}

inline void va_indices(uint64_t gpuVa, uint32_t outIdx[4]) {
    outIdx[0] = static_cast<uint32_t>((gpuVa >> 39) & 0x1FFULL); // PDB2
    outIdx[1] = static_cast<uint32_t>((gpuVa >> 30) & 0x1FFULL); // PDB1
    outIdx[2] = static_cast<uint32_t>((gpuVa >> 21) & 0x1FFULL); // PDB0
    outIdx[3] = static_cast<uint32_t>((gpuVa >> 12) & 0x1FFULL); // PTB
}

inline bool compute_pt_layout(uint64_t surfaceBytes, uint64_t maxSurfaceBytes, PtLayout *out) {
    if (!out || surfaceBytes == 0ull || maxSurfaceBytes == 0ull) return false;
    const uint64_t cap = (maxSurfaceBytes < kPdb0SpanBytes) ? maxSurfaceBytes : kPdb0SpanBytes;
    const uint64_t alignedBytes = (surfaceBytes + kPageMask) & ~kPageMask;
    if (alignedBytes < surfaceBytes || alignedBytes > cap) return false;

    const uint64_t surfacePages = alignedBytes / kPageSize;
    const uint64_t ptbPages = (surfacePages + kEntriesPerPage - 1ULL) / kEntriesPerPage;
    if (ptbPages == 0ull || ptbPages > kEntriesPerPage) return false;

    out->surfacePages = surfacePages;
    out->ptbPages     = ptbPages;
    out->totalPtPages = 3ULL + ptbPages; // page 0=PDB2, 1=PDB1, 2=PDB0, 3..=PTB[k]
    out->totalPtBytes = out->totalPtPages * kPageSize;
    out->vaBase       = kDisplayVaBase;
    out->vaEndPfn     = ((kDisplayVaBase + alignedBytes) >> 12) - 1ULL;
    return true;
}

inline bool vram_range_ok(uint64_t mcAddr, uint64_t sizeBytes,
                          uint64_t vramStart, uint64_t vramSize) {
    if (sizeBytes == 0ull || vramSize == 0ull) return false;
    if ((mcAddr & kPageMask) != 0ull) return false;
    if (mcAddr < vramStart) return false;
    const uint64_t offset = mcAddr - vramStart;
    if (offset >= vramSize) return false;
    if (sizeBytes > vramSize - offset) return false;
    return true;
}

inline bool vram_mc_to_walker_pa(uint64_t mcAddr, uint64_t vramStart,
                                 uint64_t vramSize, uint64_t vramBaseOffset,
                                 uint64_t *outPa) {
    if (!outPa) return false;
    if (!vram_range_ok(mcAddr, kPageSize, vramStart, vramSize)) return false;
    const uint64_t off = mcAddr - vramStart;
    if (vramBaseOffset > 0xFFFFFFFFFFFFFFFFull - off) return false;
    const uint64_t pa = vramBaseOffset + off;
    if ((pa & ~kPteAddrMask) != 0ull) return false;
    *outPa = pa;
    return true;
}

inline bool build_pde(uint64_t nextLevelMc, uint64_t vramStart,
                      uint64_t vramSize, uint64_t *outPde) {
    if (!outPde) return false;
    if (!vram_range_ok(nextLevelMc, kPageSize, vramStart, vramSize)) return false;
    *outPde = (nextLevelMc & kPteAddrMask) | kPteValid;
    return true;
}

inline bool build_pde_walker(uint64_t nextLevelMc, uint64_t vramStart,
                             uint64_t vramSize, uint64_t vramBaseOffset,
                             uint64_t *outPde) {
    if (!outPde) return false;
    uint64_t pa = 0ull;
    if (!vram_mc_to_walker_pa(nextLevelMc, vramStart, vramSize, vramBaseOffset, &pa)) return false;
    *outPde = (pa & kPteAddrMask) | kPteValid;
    return true;
}

// Builds a strictly read-only VRAM leaf PTE for DCN HUBP.
// Rejects any non-VRAM address so PTE.DCC on system memory is impossible.
inline bool build_vram_leaf_pte(uint64_t vramMcAddr, uint64_t vramStart,
                                uint64_t vramSize, bool enableDcc,
                                uint64_t *outPte) {
    if (!outPte) return false;
    if (!vram_range_ok(vramMcAddr, kPageSize, vramStart, vramSize)) return false;
    uint64_t pte = (vramMcAddr & kPteAddrMask) | kPteValid | kPteReadable | kPteIsPte;
    if (enableDcc) {
        pte |= kPteDccGfx12;
    }
    *outPte = pte;
    return true;
}

// Walker-PA variant translating MC address -> (mc - vramStart) + vramBaseOffset for real GFX12 MMHUB.
// Strictly rejects any non-VRAM address so PTE.DCC on system memory is impossible.
inline bool build_vram_leaf_pte_walker(uint64_t vramMcAddr, uint64_t vramStart,
                                       uint64_t vramSize, uint64_t vramBaseOffset,
                                       bool enableDcc, uint64_t *outPte) {
    if (!outPte) return false;
    uint64_t pa = 0ull;
    if (!vram_mc_to_walker_pa(vramMcAddr, vramStart, vramSize, vramBaseOffset, &pa)) return false;
    uint64_t pte = (pa & kPteAddrMask) | kPteValid | kPteReadable | kPteIsPte;
    if (enableDcc) {
        pte |= kPteDccGfx12;
    }
    *outPte = pte;
    return true;
}

inline uint32_t build_context15_cntl(uint32_t currentVal, uint32_t depth,
                                     uint32_t blockSizeMinus9, bool enable) {
    uint32_t v = currentVal;
    v &= ~(kCtxEnableBit | kCtxDepthMask | kCtxBlockSizeMask | kCtxRetryFaultBit);
    if (enable) v |= kCtxEnableBit;
    v |= ((depth & 0x3u) << kCtxDepthShift);
    v |= ((blockSizeMinus9 & 0xFu) << kCtxBlockSizeShift);
    v |= kCtxDefaultFaultBits;
    // RETRY_PERMISSION_OR_INVALID_PAGE_FAULT stays 0 (fail-closed non-retry).
    return v;
}

enum class DisplayVmSlotState : uint8_t {
    kFree        = 0u,
    kActive      = 1u,
    kQuarantined = 2u,
};

struct DisplayVmSlot {
    DisplayVmSlotState state        { DisplayVmSlotState::kFree };
    uint64_t           boToken      { 0ull };
    uint64_t           vramMc       { 0ull };
    uint64_t           alignedBytes { 0ull };
    uint64_t           gpuVa        { 0ull };
    uint32_t           ptbPages     { 0u };
    uint32_t           refCount     { 0u };
    bool               dcc          { false };
};

// Pure MMHUB VMID 15 VA slot table tracking live/retiring GarnetSharedVramBo mappings.
// Enforces VRAM-only bounds and defers VA slot recycling until PipeFlipTable EARLIEST_INUSE retirement.
struct DisplayVmSlotTable {
    DisplayVmSlot slots[kMaxDisplayVmSlots] {};
    uint32_t      activeCount      { 0u };
    uint32_t      quarantinedCount { 0u };
    uint64_t      mapHits          { 0ull };
    uint64_t      mapMisses        { 0ull };
    uint64_t      unmaps           { 0ull };
    uint64_t      sysmemRejects    { 0ull };

    void reset_all() {
        for (uint32_t i = 0u; i < kMaxDisplayVmSlots; ++i) {
            slots[i] = DisplayVmSlot {};
        }
        activeCount = 0u;
        quarantinedCount = 0u;
    }

    int find_active(uint64_t boToken) const {
        if (boToken == 0ull) return -1;
        for (uint32_t i = 0u; i < kMaxDisplayVmSlots; ++i) {
            if (slots[i].state == DisplayVmSlotState::kActive && slots[i].boToken == boToken) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool acquire_or_alloc(uint64_t boToken, uint64_t vramMc, uint64_t sizeBytes, bool dcc,
                          uint64_t vramStart, uint64_t vramSize,
                          uint32_t *outSlotIdx, uint64_t *outGpuVa,
                          uint32_t *outPtbPages, bool *outIsNew) {
        if (outSlotIdx) *outSlotIdx = 0u;
        if (outGpuVa) *outGpuVa = 0ull;
        if (outPtbPages) *outPtbPages = 0u;
        if (outIsNew) *outIsNew = false;

        if (boToken == 0ull || sizeBytes == 0ull) return false;
        const uint64_t alignedBytes = (sizeBytes + kPageMask) & ~kPageMask;
        if (alignedBytes < sizeBytes || alignedBytes > kDisplayVaSlotStride) return false;
        if (!vram_range_ok(vramMc, alignedBytes, vramStart, vramSize)) {
            ++sysmemRejects;
            return false;
        }
        const uint64_t surfacePages = alignedBytes / kPageSize;
        const uint32_t ptbPages = static_cast<uint32_t>((surfacePages + kEntriesPerPage - 1ULL) / kEntriesPerPage);
        if (ptbPages == 0u || ptbPages > kDisplayVmPde0PerSlot) return false;

        const int existing = find_active(boToken);
        if (existing >= 0) {
            DisplayVmSlot &s = slots[existing];
            if (s.vramMc != vramMc || s.alignedBytes != alignedBytes || s.dcc != dcc) {
                return false;
            }
            ++s.refCount;
            ++mapHits;
            if (outSlotIdx) *outSlotIdx = static_cast<uint32_t>(existing);
            if (outGpuVa) *outGpuVa = s.gpuVa;
            if (outPtbPages) *outPtbPages = s.ptbPages;
            if (outIsNew) *outIsNew = false;
            return true;
        }

        for (uint32_t i = 0u; i < kMaxDisplayVmSlots; ++i) {
            if (slots[i].state == DisplayVmSlotState::kFree) {
                DisplayVmSlot &s = slots[i];
                s.state        = DisplayVmSlotState::kActive;
                s.boToken      = boToken;
                s.vramMc       = vramMc;
                s.alignedBytes = alignedBytes;
                s.gpuVa        = slot_va_base(i);
                s.ptbPages     = ptbPages;
                s.refCount     = 1u;
                s.dcc          = dcc;
                ++activeCount;
                ++mapMisses;
                if (outSlotIdx) *outSlotIdx = i;
                if (outGpuVa) *outGpuVa = s.gpuVa;
                if (outPtbPages) *outPtbPages = ptbPages;
                if (outIsNew) *outIsNew = true;
                return true;
            }
        }
        return false;
    }

    // Rolls back a freshly allocated slot when VRAM PT allocation or TLB flush fails before publish.
    void abort_new_slot(uint32_t slotIdx) {
        if (slotIdx >= kMaxDisplayVmSlots) return;
        if (slots[slotIdx].state == DisplayVmSlotState::kActive && slots[slotIdx].refCount == 1u) {
            slots[slotIdx] = DisplayVmSlot {};
            if (activeCount > 0u) --activeCount;
        }
    }

    bool release(uint64_t boToken, bool leak,
                 uint32_t *outSlotIdx, bool *outNeedsUnmap, uint32_t *outPtbPages) {
        if (outSlotIdx) *outSlotIdx = 0u;
        if (outNeedsUnmap) *outNeedsUnmap = false;
        if (outPtbPages) *outPtbPages = 0u;

        const int idx = find_active(boToken);
        if (idx < 0) return false;
        DisplayVmSlot &s = slots[idx];
        if (s.refCount > 1u) {
            --s.refCount;
            if (outSlotIdx) *outSlotIdx = static_cast<uint32_t>(idx);
            return true;
        }
        const uint32_t ptbPages = s.ptbPages;
        if (outSlotIdx) *outSlotIdx = static_cast<uint32_t>(idx);
        if (outPtbPages) *outPtbPages = ptbPages;
        if (activeCount > 0u) --activeCount;
        if (leak) {
            s.state    = DisplayVmSlotState::kQuarantined;
            s.refCount = 0u;
            ++quarantinedCount;
            if (outNeedsUnmap) *outNeedsUnmap = false;
        } else {
            s = DisplayVmSlot {};
            ++unmaps;
            if (outNeedsUnmap) *outNeedsUnmap = true;
        }
        return true;
    }
};

} // namespace garnetdispvm
