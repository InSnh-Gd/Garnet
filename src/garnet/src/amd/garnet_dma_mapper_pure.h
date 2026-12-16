// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_dma_mapper_pure.h: Pure C++17 state machines for native AppleVTD
// (IOMapper) policy resolution, fail-closed IOVA/segment validation,
// persistent mapping & hang-quarantine lifecycle, concurrent multi-slot
// VMID 0 GART range allocation with generational lazy TLB invalidation,
// bounded LRU persistent IOVA cache with S3 epoch eviction, and A/B DMA
// readback latency telemetry.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace garnet_dma {

constexpr uint64_t kGpuPageSize           = 4096ull;
constexpr uint32_t kGpuPageShift          = 12u;
constexpr uint8_t  kGpuDmaAddressBits     = 44u;
constexpr uint64_t kGpuDmaCeiling         = (1ull << kGpuDmaAddressBits);

// XNU IOMapper::gSystem low-bit pending sentinels (kUnknown = 1, kHasMapper = 2).
constexpr uintptr_t kSystemMapperWaitMask = 3u;

constexpr bool system_mapper_is_pending_sentinel(uintptr_t raw) {
    return (raw & kSystemMapperWaitMask) != 0u;
}

constexpr bool system_mapper_ptr_valid(uintptr_t raw) {
    return raw != 0u && !system_mapper_is_pending_sentinel(raw);
}

// Multi-slot VMID 0 GART paging arena defaults (512 MiB = 32 x 16 MiB slots
// inside a 1 GiB VMID 0 GART, leaving 512 MiB for static rings/fences/UMQ/S3).
constexpr uint32_t kGartPagingMaxSlots    = 32u;
constexpr uint64_t kGartPagingSlotBytes   = 16ull << 20; // 16 MiB per slot
constexpr uint32_t kGartPagingSlotPages   = static_cast<uint32_t>(kGartPagingSlotBytes >> kGpuPageShift);

// Bounded LRU persistent IOVA cache defaults (GarnetSharedVramBo paging).
constexpr uint32_t kLruIovaMaxEntries     = 256u;
constexpr uint64_t kLruIovaDefaultMaxBytes = 256ull << 20; // 256 MiB wired IOVA cap

// Latency reservoir size for exact sliding-window median (p50) and p95.
constexpr uint32_t kLatencySampleCap      = 256u;

// Diag action numbers (disjoint from 50..51, 62, 74, 82/84, 91..94, 99, 100, 104, 106, 108..116).
constexpr uint32_t kActDmaStat            = 117u;
constexpr uint32_t kActDmaBench           = 118u;

enum class DmaMapperMode : uint32_t {
    DisabledNoIommu            = 0u,
    ActiveSystemMapper         = 1u,
    ActiveDeviceMapper         = 2u,
    RefusedKillSwitchWithIommu = 3u,
};

struct MapperPolicyDecision {
    DmaMapperMode mode         { DmaMapperMode::DisabledNoIommu };
    bool          iommuActive  { false };
    bool          domainBound  { false };
    bool          admitLoad    { true };
    bool          useRamtop    { true };
};

// Default-ON when AppleVTD is detected by macOS. Setting garnet-iommu=0 while
// a system or device IOMapper is present fails closed (refuses driver load
// rather than bypassing DMA protection with raw physical addresses).
constexpr MapperPolicyDecision resolve_mapper_policy(bool iommuArgPresent,
                                                     uint32_t iommuArgVal,
                                                     bool systemMapperPresent,
                                                     bool deviceMapperPresent) {
    const bool killSwitchOff = iommuArgPresent && (iommuArgVal == 0u);
    const bool anyMapper = systemMapperPresent || deviceMapperPresent;
    if (killSwitchOff) {
        if (anyMapper) {
            return MapperPolicyDecision {
                DmaMapperMode::RefusedKillSwitchWithIommu,
                /*iommuActive=*/true,
                /*domainBound=*/deviceMapperPresent,
                /*admitLoad=*/false,
                /*useRamtop=*/false,
            };
        }
        return MapperPolicyDecision {
            DmaMapperMode::DisabledNoIommu,
            /*iommuActive=*/false,
            /*domainBound=*/false,
            /*admitLoad=*/true,
            /*useRamtop=*/true,
        };
    }
    if (deviceMapperPresent) {
        return MapperPolicyDecision {
            DmaMapperMode::ActiveDeviceMapper,
            /*iommuActive=*/true,
            /*domainBound=*/true,
            /*admitLoad=*/true,
            /*useRamtop=*/false,
        };
    }
    if (systemMapperPresent) {
        return MapperPolicyDecision {
            DmaMapperMode::ActiveSystemMapper,
            /*iommuActive=*/true,
            /*domainBound=*/false,
            /*admitLoad=*/true,
            /*useRamtop=*/false,
        };
    }
    return MapperPolicyDecision {
        DmaMapperMode::DisabledNoIommu,
        /*iommuActive=*/false,
        /*domainBound=*/false,
        /*admitLoad=*/true,
        /*useRamtop=*/true,
    };
}

constexpr const char *mapper_mode_name(DmaMapperMode mode) {
    switch (mode) {
        case DmaMapperMode::DisabledNoIommu:            return "off-no-iommu";
        case DmaMapperMode::ActiveSystemMapper:         return "active-system";
        case DmaMapperMode::ActiveDeviceMapper:         return "active-device";
        case DmaMapperMode::RefusedKillSwitchWithIommu: return "refused-killswitch";
    }
    return "unknown";
}

// Strict fail-closed invariant: when AppleVTD is active, never allow a raw
// physical-address fallback if IODMACommand mapping fails.
constexpr bool allow_physical_fallback(bool iommuActive) {
    return !iommuActive;
}

constexpr uint64_t dma_ceiling_for_bits(uint8_t addressBits) {
    if (addressBits == 0u || addressBits >= 64u) return 0ull; // 0 => full 64-bit space
    return 1ull << addressBits;
}

// Validate a single DMA/IOVA segment against address-bit ceiling, alignment,
// non-zero address, and overflow.
constexpr bool validate_dma_segment(uint64_t iova, uint64_t segLen,
                                    uint64_t minRequiredLen, uint64_t alignment,
                                    uint8_t addressBits) {
    if (iova == 0ull || segLen == 0ull || segLen < minRequiredLen) return false;
    if (alignment > 1ull) {
        if ((alignment & (alignment - 1ull)) != 0ull) return false;
        if ((iova & (alignment - 1ull)) != 0ull) return false;
    }
    if (iova > UINT64_MAX - segLen) return false;
    const uint64_t ceiling = dma_ceiling_for_bits(addressBits);
    if (ceiling != 0ull) {
        if (iova >= ceiling || segLen > ceiling - iova) return false;
    }
    return true;
}

struct DmaSegment {
    uint64_t addr { 0ull };
    uint64_t len  { 0ull };
};

enum class SegmentExpandStatus : uint32_t {
    Ok              = 0u,
    BadArg          = 1u,
    InvalidSegment  = 2u,
    AddressOutOfCap = 3u,
    Misaligned      = 4u,
    OverflowPages   = 5u,
    Truncated       = 6u,
};

// Expand a sequence of DMA segments (contiguous IOVA or scatter-gather) into
// 4 KiB page-aligned bus/IOVA addresses. Handles sub-page start offsets
// cleanly when subPageStartOff > 0 (e.g., slice paging inside an IOSurface MD).
inline SegmentExpandStatus expand_segments_to_pages(const DmaSegment *segs,
                                                    uint32_t segCount,
                                                    uint64_t expectedBytes,
                                                    uint8_t addressBits,
                                                    uint64_t *outPages,
                                                    uint32_t maxPages,
                                                    uint32_t *outPageCount) {
    if (outPageCount) *outPageCount = 0u;
    if (!segs || segCount == 0u || !outPages || maxPages == 0u || expectedBytes == 0ull) {
        return SegmentExpandStatus::BadArg;
    }
    const uint64_t ceiling = dma_ceiling_for_bits(addressBits);
    uint32_t pageIdx = 0u;
    uint64_t coveredBytes = 0ull;

    for (uint32_t s = 0u; s < segCount && coveredBytes < expectedBytes; ++s) {
        const uint64_t addr = segs[s].addr;
        const uint64_t len  = segs[s].len;
        if (addr == 0ull || len == 0ull || addr > UINT64_MAX - len) {
            return SegmentExpandStatus::InvalidSegment;
        }
        if (ceiling != 0ull && (addr >= ceiling || len > ceiling - addr)) {
            return SegmentExpandStatus::AddressOutOfCap;
        }

        const uint64_t basePage = addr & ~(kGpuPageSize - 1ull);
        const uint64_t subOff   = addr - basePage;
        // Internal segments (after the first byte) must start on a page boundary
        // unless this is the very first segment carrying a sub-page offset.
        if (coveredBytes != 0ull && subOff != 0ull) {
            return SegmentExpandStatus::Misaligned;
        }

        const uint64_t remain = expectedBytes - coveredBytes;
        const uint64_t take   = (len < remain) ? len : remain;
        const uint64_t span   = subOff + take;
        const uint64_t nPages = (span + kGpuPageSize - 1ull) >> kGpuPageShift;
        if (nPages == 0ull || nPages > static_cast<uint64_t>(maxPages - pageIdx)) {
            return SegmentExpandStatus::OverflowPages;
        }
        // Check upper page boundary against DMA ceiling too.
        const uint64_t mappedBytes = nPages << kGpuPageShift;
        if (ceiling != 0ull && (basePage >= ceiling || mappedBytes > ceiling - basePage)) {
            return SegmentExpandStatus::AddressOutOfCap;
        }

        for (uint64_t p = 0ull; p < nPages; ++p) {
            outPages[pageIdx++] = basePage + (p << kGpuPageShift);
        }
        coveredBytes += take;
    }

    if (coveredBytes < expectedBytes) {
        return SegmentExpandStatus::Truncated;
    }
    if (outPageCount) *outPageCount = pageIdx;
    return SegmentExpandStatus::Ok;
}

// ---- Persistent Mapping State Machine & Hang Quarantine ----

enum class MappingLifecycle : uint8_t {
    Empty       = 0u,
    Prepared    = 1u,
    Completed   = 2u,
    Quarantined = 3u,
};

struct MappingStateTracker {
    MappingLifecycle state       { MappingLifecycle::Empty };
    uint64_t         mappedBytes { 0ull };
    uint64_t         s3Epoch     { 0ull };
    bool             iommuMapped { false };

    bool begin_prepare(uint64_t bytes, uint64_t epoch, bool iommu) {
        if (state != MappingLifecycle::Empty && state != MappingLifecycle::Completed) {
            return false;
        }
        if (bytes == 0ull) return false;
        state       = MappingLifecycle::Prepared;
        mappedBytes = bytes;
        s3Epoch     = epoch;
        iommuMapped = iommu;
        return true;
    }

    bool complete_normal() {
        if (state != MappingLifecycle::Prepared) return false;
        state       = MappingLifecycle::Completed;
        mappedBytes = 0ull;
        return true;
    }

    bool quarantine_on_hang() {
        if (state != MappingLifecycle::Prepared) return false;
        state = MappingLifecycle::Quarantined;
        return true;
    }

    bool is_live_for_epoch(uint64_t curEpoch) const {
        return state == MappingLifecycle::Prepared && s3Epoch == curEpoch;
    }
};

// ---- Concurrent Multi-Slot VMID 0 GART Allocator + Generational Lazy TLB ----

struct GartPagingSlot {
    bool     inUse          { false };
    bool     dirty          { false }; // PTEs written since last flush covering this slot
    uint64_t dirtyTlbGen    { 0ull };  // tlbGen at which PTEs were last written
    uint64_t slotMc         { 0ull };  // VMID 0 GART MC base address of this slot
    uint64_t cachedKey      { 0ull };  // Optional (boKey) tag for warm slot reuse
    uint64_t cachedMdKey    { 0ull };  // Optional (mdPtr) tag for warm slot reuse
    uint64_t cachedSliceOff { 0ull };  // Byte offset inside MD mapped into this slot
    uint32_t cachedPages    { 0u };    // Number of pages currently mapped in this slot
    uint64_t cachedEpoch    { 0ull };  // s3Epoch when slot was populated
    uint64_t hwKey          { 0ull };  // BO key whose PTEs currently live in hardware GART
    uint64_t hwMdKey        { 0ull };  // MD key whose PTEs currently live in hardware GART
    uint32_t hwPages        { 0u };    // High-water hardware PTE count programmed in this slot
    uint64_t retiringKey    { 0ull };  // Previous BO key being overwritten until flush/overwrite completes
    uint64_t retiringMdKey  { 0ull };  // Previous MD key being overwritten until flush/overwrite completes
    uint64_t lastUseTick    { 0ull };
};

struct GartSlotAcquire {
    bool     ok           { false };
    uint32_t slotIndex    { 0u };
    uint64_t slotMc       { 0ull };
    bool     warmHit      { false }; // Slot already holds exact PTEs -> 0 PTE writes, 0 TLB flush
    bool     needTlbFlush { false }; // True if overwriting dirty PTEs from current TLB gen
    uint32_t prevHwPages  { 0u };    // Prior live hardware PTE count for tail dummy-clearing on shrink
};

struct GartClearSlot {
    uint32_t slotIndex { 0u };
    uint64_t slotMc    { 0ull };
    uint32_t pages     { 0u };
};

struct GartSlotAllocator {
    uint64_t       arenaBaseMc  { 0ull };
    uint64_t       slotBytes    { kGartPagingSlotBytes };
    uint32_t       slotCount    { 0u };
    uint64_t       tlbGen       { 1ull };
    uint64_t       s3Epoch      { 1ull };
    uint64_t       tick         { 0ull };
    uint64_t       warmHits     { 0ull };
    uint64_t       flushesSaved { 0ull };
    uint64_t       flushesDone  { 0ull };
    GartPagingSlot slots[kGartPagingMaxSlots] {};

    bool init(uint64_t baseMc, uint32_t numSlots, uint64_t bytesPerSlot = kGartPagingSlotBytes) {
        if (baseMc == 0ull || (baseMc & (kGpuPageSize - 1ull)) != 0ull ||
            numSlots == 0u || numSlots > kGartPagingMaxSlots ||
            bytesPerSlot == 0ull || (bytesPerSlot & (kGpuPageSize - 1ull)) != 0ull) {
            return false;
        }
        arenaBaseMc  = baseMc;
        slotBytes    = bytesPerSlot;
        slotCount    = numSlots;
        tlbGen       = 1ull;
        s3Epoch      = 1ull;
        tick         = 0ull;
        warmHits     = 0ull;
        flushesSaved = 0ull;
        flushesDone  = 0ull;
        for (uint32_t i = 0u; i < kGartPagingMaxSlots; ++i) {
            slots[i] = GartPagingSlot {};
            if (i < numSlots) {
                slots[i].slotMc      = baseMc + static_cast<uint64_t>(i) * bytesPerSlot;
                slots[i].dirtyTlbGen = tlbGen; // First use of every slot must flush VMID 0 TLB
            }
        }
        return true;
    }

    uint32_t in_use_count() const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < slotCount; ++i) {
            if (slots[i].inUse) ++n;
        }
        return n;
    }

    // Acquire a GART paging slot.
    // Priority:
    //   1. Free slot that already holds the exact warm (boKey, mdKey, sliceOff, nPages, s3Epoch) mapping -> 0 PTE writes, 0 TLB flushes.
    //   2. Free clean slot (never dirtied or dirtied in an older tlbGen < current tlbGen) -> write PTEs, 0 TLB flush required if never valid? Wait:
    //      if a slot was previously used and flushed (dirtyTlbGen < tlbGen), its old TLB entries were already invalidated!
    //      Wait: if old valid PTEs were rewritten to new valid PTEs after a flush that occurred AFTER release, no stale TLB entry exists.
    //      We mark dirty=false when a global VMID 0 TLB flush advances tlbGen for all !inUse slots!
    //   3. Least-recently-used free dirty slot -> requires 1 VMID 0 TLB flush after writing PTEs; calling note_tlb_flushed() cleans all other !inUse dirty slots!
    GartSlotAcquire acquire(uint64_t boKey, uint64_t mdKey, uint64_t sliceOff,
                            uint32_t nPages, bool allowWarmReuse) {
        GartSlotAcquire out {};
        if (slotCount == 0u || nPages == 0u ||
            static_cast<uint64_t>(nPages) * kGpuPageSize > slotBytes) {
            return out;
        }

        // 1. Warm reuse match (only when caller confirms persistent IOVA mapping is still cached & live).
        if (allowWarmReuse && boKey != 0ull && mdKey != 0ull) {
            for (uint32_t i = 0u; i < slotCount; ++i) {
                GartPagingSlot &s = slots[i];
                if (!s.inUse && s.cachedKey == boKey && s.cachedMdKey == mdKey &&
                    s.cachedSliceOff == sliceOff && s.cachedPages == nPages &&
                    s.cachedEpoch == s3Epoch && !s.dirty) {
                    s.inUse       = true;
                    s.lastUseTick = ++tick;
                    ++warmHits;
                    ++flushesSaved;
                    out.ok           = true;
                    out.slotIndex    = i;
                    out.slotMc       = s.slotMc;
                    out.warmHit      = true;
                    out.needTlbFlush = false;
                    out.prevHwPages  = s.hwPages;
                    return out;
                }
            }
        }

        // 2. Clean free slot (never used since init/S3, or already invalidated by a prior global VMID 0 flush).
        //    Pick an untouched slot first, then LRU clean slot so warm entries stay alive as long as possible.
        uint32_t chosen = slotCount;
        uint64_t bestTick = UINT64_MAX;
        for (uint32_t i = 0u; i < slotCount; ++i) {
            const GartPagingSlot &s = slots[i];
            if (s.inUse) continue;
            const bool isClean = (!s.dirty && s.cachedPages == 0u);
            if (isClean && s.lastUseTick < bestTick) {
                bestTick = s.lastUseTick;
                chosen = i;
            }
        }
        if (chosen < slotCount) {
            GartPagingSlot &s = slots[chosen];
            const uint32_t prevHw = s.hwPages;
            if (prevHw > 0u) {
                s.retiringKey   = s.hwKey;
                s.retiringMdKey = s.hwMdKey;
            }
            s.inUse          = true;
            s.cachedKey      = boKey;
            s.cachedMdKey    = mdKey;
            s.cachedSliceOff = sliceOff;
            s.cachedPages    = nPages;
            s.cachedEpoch    = s3Epoch;
            s.hwKey          = boKey;
            s.hwMdKey        = mdKey;
            s.hwPages        = (nPages > prevHw) ? nPages : prevHw;
            s.lastUseTick    = ++tick;
            // First fill of a virgin/flushed-dummy slot: still flush once unless we know
            // hardware never cached negative/dummy PTEs. On RDNA4, dummy PTEs ARE valid
            // (mapped to dummy_page_bus), so overwriting PTEs in a slot whose dummy PTEs
            // were never touched needs no flush ONLY if never accessed; to be 100% immune
            // to speculative prefetch of previously valid PTEs, require a flush whenever
            // the slot was ever populated before, and skip only if fresh since reset/flush.
            const bool needFlush = (s.dirtyTlbGen == tlbGen);
            s.dirty       = needFlush;
            s.dirtyTlbGen = tlbGen;
            if (!needFlush) {
                ++flushesSaved;
            }
            out.ok           = true;
            out.slotIndex    = chosen;
            out.slotMc       = s.slotMc;
            out.warmHit      = false;
            out.needTlbFlush = needFlush;
            out.prevHwPages  = prevHw;
            return out;
        }

        // 3. Reclaim LRU free slot (overwriting prior PTEs -> requires TLB flush after PTE write).
        for (uint32_t i = 0u; i < slotCount; ++i) {
            const GartPagingSlot &s = slots[i];
            if (s.inUse) continue;
            if (s.lastUseTick < bestTick) {
                bestTick = s.lastUseTick;
                chosen = i;
            }
        }
        if (chosen >= slotCount) {
            return out; // All slots concurrently busy
        }

        GartPagingSlot &s = slots[chosen];
        const bool alreadyFlushedSinceLastUse = (!s.dirty && s.dirtyTlbGen < tlbGen && s.cachedPages == 0u);
        const uint32_t prevHw = s.hwPages;
        if (prevHw > 0u) {
            s.retiringKey   = s.hwKey;
            s.retiringMdKey = s.hwMdKey;
        }
        s.inUse          = true;
        s.dirty          = true;
        s.dirtyTlbGen    = tlbGen;
        s.cachedKey      = boKey;
        s.cachedMdKey    = mdKey;
        s.cachedSliceOff = sliceOff;
        s.cachedPages    = nPages;
        s.cachedEpoch    = s3Epoch;
        s.hwKey          = boKey;
        s.hwMdKey        = mdKey;
        s.hwPages        = (nPages > prevHw) ? nPages : prevHw;
        s.lastUseTick    = ++tick;

        out.ok           = true;
        out.slotIndex    = chosen;
        out.slotMc       = s.slotMc;
        out.warmHit      = false;
        out.needTlbFlush = !alreadyFlushedSinceLastUse;
        out.prevHwPages  = prevHw;
        if (!out.needTlbFlush) {
            ++flushesSaved;
        }
        return out;
    }

    // Called after a non-flushing overwrite completes PTE + tail dummy writes.
    void note_slot_overwritten(uint32_t slotIndex, uint32_t nPages) {
        if (slotIndex >= slotCount) return;
        GartPagingSlot &s = slots[slotIndex];
        s.retiringKey   = 0ull;
        s.retiringMdKey = 0ull;
        s.hwPages       = nPages;
    }

    // Called after a VMID 0 GFXHUB TLB flush completes for slotIndex: advances
    // tlbGen, marks slotIndex clean & warm, and marks all other !inUse dirty
    // slots clean (their stale translations were just flushed for free!).
    void note_tlb_flushed(uint32_t slotIndex) {
        ++tlbGen;
        ++flushesDone;
        if (slotIndex < slotCount) {
            slots[slotIndex].dirty         = false;
            slots[slotIndex].dirtyTlbGen   = tlbGen;
            slots[slotIndex].retiringKey   = 0ull;
            slots[slotIndex].retiringMdKey = 0ull;
            if (slots[slotIndex].cachedPages > 0u) {
                slots[slotIndex].hwPages = slots[slotIndex].cachedPages;
            }
        }
        for (uint32_t i = 0u; i < slotCount; ++i) {
            if (i != slotIndex && !slots[i].inUse && slots[i].dirty) {
                slots[i].dirty = false;
                slots[i].cachedKey   = 0ull;
                slots[i].cachedMdKey = 0ull;
                slots[i].cachedPages = 0u;
            }
        }
    }

    // Release a slot after SDMA completes. If keepWarm is true (persistent IOVA
    // remains cached), preserve its warm tag so hot surfaces reuse it with 0 PTE
    // writes and 0 TLB flushes! Otherwise (or if invalidated/unflushed while in
    // flight) mark dirty at the current tlbGen so the next non-warm reuse flushes.
    void release(uint32_t slotIndex, bool keepWarm) {
        if (slotIndex >= slotCount) return;
        GartPagingSlot &s = slots[slotIndex];
        s.inUse = false;
        if (!keepWarm || s.cachedPages == 0u || s.dirty) {
            s.dirty       = true;
            s.dirtyTlbGen = tlbGen;
            s.cachedKey   = 0ull;
            s.cachedMdKey = 0ull;
            s.cachedPages = 0u;
        }
    }

    static bool key_matches_pair(uint64_t slotBo, uint64_t slotMd, uint64_t boKey, uint64_t mdKey) {
        if (boKey != 0ull) {
            return slotBo == boKey && (mdKey == 0ull || slotMd == mdKey);
        }
        return mdKey != 0ull && slotMd == mdKey;
    }

    // Claim all idle (!inUse) slots whose warm tag, live hardware PTEs, or
    // retiring PTEs reference (boKey, mdKey) so the caller can overwrite their
    // hardware PTEs with dummyPte and flush VMID 0 TLB strictly BEFORE unmapping
    // the underlying AppleVTD IOVA. Claimed slots are marked inUse=true so no
    // concurrent acquire() can race with dummy PTE writes. If any matching slot
    // is currently inUse (or out[] lacks capacity), *outHadBusyMatch is set true
    // and its warm tag is cleared so the caller waits or quarantines fail-closed.
    uint32_t claim_slots_for_key(uint64_t boKey, uint64_t mdKey,
                                 GartClearSlot *out, uint32_t cap,
                                 bool *outHadBusyMatch) {
        if (boKey == 0ull && mdKey == 0ull) return 0u;
        uint32_t count = 0u;
        for (uint32_t i = 0u; i < slotCount; ++i) {
            GartPagingSlot &s = slots[i];
            const bool matchCached = key_matches_pair(s.cachedKey, s.cachedMdKey, boKey, mdKey);
            const bool matchHwCurr = (s.hwPages > 0u) &&
                                     key_matches_pair(s.hwKey, s.hwMdKey, boKey, mdKey);
            const bool matchRetiring = (s.hwPages > 0u) &&
                                       key_matches_pair(s.retiringKey, s.retiringMdKey, boKey, mdKey);
            if (!matchCached && !matchHwCurr && !matchRetiring) continue;

            if (s.inUse) {
                if (matchCached || matchHwCurr) {
                    s.cachedKey   = 0ull;
                    s.cachedMdKey = 0ull;
                    s.cachedPages = 0u;
                    s.dirty       = true;
                    s.dirtyTlbGen = tlbGen;
                }
                if (outHadBusyMatch) *outHadBusyMatch = true;
                continue;
            }

            const uint32_t clearPages = (s.hwPages > s.cachedPages) ? s.hwPages : s.cachedPages;
            if (clearPages == 0u) {
                s.cachedKey     = 0ull;
                s.cachedMdKey   = 0ull;
                s.cachedPages   = 0u;
                s.hwKey         = 0ull;
                s.hwMdKey       = 0ull;
                s.retiringKey   = 0ull;
                s.retiringMdKey = 0ull;
                s.dirty         = true;
                s.dirtyTlbGen   = tlbGen;
                continue;
            }

            if (!out || count >= cap) {
                s.cachedKey   = 0ull;
                s.cachedMdKey = 0ull;
                s.cachedPages = 0u;
                s.dirty       = true;
                s.dirtyTlbGen = tlbGen;
                if (outHadBusyMatch) *outHadBusyMatch = true;
                continue;
            }

            out[count++] = GartClearSlot { i, s.slotMc, clearPages };
            s.inUse         = true;
            s.dirty         = true;
            s.dirtyTlbGen   = tlbGen;
            s.cachedKey     = 0ull;
            s.cachedMdKey   = 0ull;
            s.cachedPages   = 0u;
            s.hwKey         = 0ull;
            s.hwMdKey       = 0ull;
            s.retiringKey   = 0ull;
            s.retiringMdKey = 0ull;
        }
        return count;
    }

    // Complete hardware dummy-PTE clearing for slots previously returned by
    // claim_slots_for_key(). When flushSucceeded is true, advances tlbGen and
    // releases claimed slots clean (with dirtyTlbGen = tlbGen so first reuse over
    // valid dummy PTEs flushes TLB once, matching reset_for_s3()). On failure,
    // releases slots dirty with hwPages preserved so caller quarantines IOVAs.
    void finish_cleared_slots(const GartClearSlot *cleared, uint32_t count, bool flushSucceeded) {
        if (flushSucceeded) {
            note_tlb_flushed(kGartPagingMaxSlots);
        }
        if (!cleared) return;
        for (uint32_t k = 0u; k < count; ++k) {
            const uint32_t idx = cleared[k].slotIndex;
            if (idx >= slotCount) continue;
            GartPagingSlot &s = slots[idx];
            s.inUse          = false;
            s.cachedKey      = 0ull;
            s.cachedMdKey    = 0ull;
            s.cachedSliceOff = 0ull;
            s.cachedPages    = 0u;
            s.cachedEpoch    = 0ull;
            s.hwKey          = 0ull;
            s.hwMdKey        = 0ull;
            s.retiringKey    = 0ull;
            s.retiringMdKey  = 0ull;
            if (flushSucceeded) {
                s.dirty       = false;
                s.dirtyTlbGen = tlbGen;
                s.hwPages     = 0u;
            } else {
                s.dirty       = true;
                s.dirtyTlbGen = tlbGen;
                s.hwPages     = cleared[k].pages;
            }
        }
    }

    // Invalidate any warm slots cached for a freed BO or evicted IOVA cache entry.
    // Mark dirty unconditionally (even while inUse) so an in-flight slot cannot
    // appear clean after release().
    void invalidate_key(uint64_t boKey) {
        if (boKey == 0ull) return;
        for (uint32_t i = 0u; i < slotCount; ++i) {
            if (slots[i].cachedKey == boKey) {
                slots[i].cachedKey   = 0ull;
                slots[i].cachedMdKey = 0ull;
                slots[i].cachedPages = 0u;
                slots[i].dirty       = true;
                slots[i].dirtyTlbGen = tlbGen;
            }
        }
    }

    // S3 suspend reset: bump s3Epoch and invalidate all warm slots.
    void reset_for_s3() {
        ++s3Epoch;
        ++tlbGen;
        for (uint32_t i = 0u; i < slotCount; ++i) {
            slots[i].inUse          = false;
            slots[i].dirty          = false;
            slots[i].dirtyTlbGen    = tlbGen; // First post-S3 overwrite of dummy PTEs must flush TLB
            slots[i].cachedKey      = 0ull;
            slots[i].cachedMdKey    = 0ull;
            slots[i].cachedSliceOff = 0ull;
            slots[i].cachedPages    = 0u;
            slots[i].cachedEpoch    = 0ull;
            slots[i].hwKey          = 0ull;
            slots[i].hwMdKey        = 0ull;
            slots[i].hwPages        = 0u;
            slots[i].retiringKey    = 0ull;
            slots[i].retiringMdKey  = 0ull;
        }
    }
};

// ---- Bounded LRU Persistent IOVA Cache (Lock-Safe Victim Extraction) ----

struct LruIovaEntry {
    bool     inUse         { false };
    bool     pendingEvict  { false };
    uint64_t boKey         { 0ull };
    uint64_t mdKey         { 0ull };
    uint64_t sizeBytes     { 0ull };
    uint64_t s3Epoch       { 0ull };
    uint64_t lastUseTick   { 0ull };
    uint32_t pinnedCount   { 0u };
    void    *payload       { nullptr }; // Opaque kernel handle (e.g. CachedIovaRecord*)
};

struct LruIovaCache {
    uint64_t     maxBytes    { kLruIovaDefaultMaxBytes };
    uint64_t     usedBytes   { 0ull };
    uint32_t     entryCount  { 0u };
    uint64_t     s3Epoch     { 1ull };
    uint64_t     tick        { 0ull };
    uint64_t     hits        { 0ull };
    uint64_t     misses      { 0ull };
    uint64_t     evictions   { 0ull };
    LruIovaEntry entries[kLruIovaMaxEntries] {};

    void init(uint64_t byteCap = kLruIovaDefaultMaxBytes) {
        maxBytes   = (byteCap != 0ull) ? byteCap : kLruIovaDefaultMaxBytes;
        usedBytes  = 0ull;
        entryCount = 0u;
        s3Epoch    = 1ull;
        tick       = 0ull;
        hits       = 0ull;
        misses     = 0ull;
        evictions  = 0ull;
        for (uint32_t i = 0u; i < kLruIovaMaxEntries; ++i) {
            entries[i] = LruIovaEntry {};
        }
    }

    // Lookup and pin an entry in flight so it cannot be evicted while SDMA uses it.
    // Returns entry index [0..kLruIovaMaxEntries-1], or kLruIovaMaxEntries on miss.
    uint32_t lookup_and_pin(uint64_t boKey, uint64_t mdKey, uint64_t sizeBytes, void **outPayload) {
        if (outPayload) *outPayload = nullptr;
        if (boKey == 0ull || mdKey == 0ull || sizeBytes == 0ull) {
            ++misses;
            return kLruIovaMaxEntries;
        }
        for (uint32_t i = 0u; i < kLruIovaMaxEntries; ++i) {
            LruIovaEntry &e = entries[i];
            if (e.inUse && !e.pendingEvict && e.boKey == boKey &&
                e.mdKey == mdKey && e.sizeBytes == sizeBytes && e.s3Epoch == s3Epoch) {
                e.lastUseTick = ++tick;
                ++e.pinnedCount;
                ++hits;
                if (outPayload) *outPayload = e.payload;
                return i;
            }
        }
        ++misses;
        return kLruIovaMaxEntries;
    }

    // Unpin an entry after SDMA finishes. If it was marked pendingEvict while
    // in flight and pinnedCount drops to 0, extracts its payload into *outEvicted
    // so caller can release it strictly OUTSIDE locks.
    bool unpin(uint32_t idx, void **outEvicted) {
        if (outEvicted) *outEvicted = nullptr;
        if (idx >= kLruIovaMaxEntries || !entries[idx].inUse) return false;
        LruIovaEntry &e = entries[idx];
        if (e.pinnedCount > 0u) --e.pinnedCount;
        if (e.pinnedCount == 0u && e.pendingEvict) {
            if (outEvicted) *outEvicted = e.payload;
            usedBytes = (usedBytes >= e.sizeBytes) ? (usedBytes - e.sizeBytes) : 0ull;
            if (entryCount > 0u) --entryCount;
            e = LruIovaEntry {};
            ++evictions;
            return true;
        }
        return false;
    }

    // Insert a newly prepared persistent IOVA mapping and pin it in flight.
    // Evicts unpinned LRU victims until (usedBytes + sizeBytes <= maxBytes) and a
    // slot is free. Extracted victim payloads are written to evictedOut[] so the
    // caller releases them strictly OUTSIDE locks.
    // Returns inserted index, or kLruIovaMaxEntries if sizeBytes > maxBytes or all
    // entries are currently pinned in flight (caller uses transient uncached path).
    uint32_t insert_and_pin(uint64_t boKey, uint64_t mdKey, uint64_t sizeBytes, void *payload,
                            void **evictedOut, uint32_t evictedCap, uint32_t *outEvictedCount) {
        if (outEvictedCount) *outEvictedCount = 0u;
        if (boKey == 0ull || mdKey == 0ull || sizeBytes == 0ull || !payload || sizeBytes > maxBytes) {
            return kLruIovaMaxEntries;
        }

        uint32_t evCount = 0u;
        // First evict any stale duplicate entry for the same boKey (e.g. resized or replaced MD).
        for (uint32_t i = 0u; i < kLruIovaMaxEntries; ++i) {
            LruIovaEntry &e = entries[i];
            if (e.inUse && e.boKey == boKey) {
                if (e.pinnedCount == 0u) {
                    if (!evictedOut || evCount >= evictedCap) {
                        // Never drop e.payload when evictedOut cannot accept it; keep entry
                        // accounted and make it the oldest pendingEvict victim for future drains.
                        e.pendingEvict = true;
                        e.lastUseTick  = 0ull;
                        continue;
                    }
                    evictedOut[evCount++] = e.payload;
                    usedBytes = (usedBytes >= e.sizeBytes) ? (usedBytes - e.sizeBytes) : 0ull;
                    if (entryCount > 0u) --entryCount;
                    e = LruIovaEntry {};
                    ++evictions;
                } else {
                    e.pendingEvict = true;
                }
            }
        }

        // Evict unpinned LRU victims while over byte cap or full.
        while (usedBytes + sizeBytes > maxBytes || entryCount >= kLruIovaMaxEntries) {
            if (!evictedOut || evCount >= evictedCap) break;
            uint32_t victim = kLruIovaMaxEntries;
            uint64_t oldest = UINT64_MAX;
            for (uint32_t i = 0u; i < kLruIovaMaxEntries; ++i) {
                const LruIovaEntry &e = entries[i];
                if (e.inUse && e.pinnedCount == 0u && e.lastUseTick < oldest) {
                    oldest = e.lastUseTick;
                    victim = i;
                }
            }
            if (victim >= kLruIovaMaxEntries) {
                break; // All remaining entries are actively pinned in flight
            }
            LruIovaEntry &v = entries[victim];
            evictedOut[evCount++] = v.payload;
            usedBytes = (usedBytes >= v.sizeBytes) ? (usedBytes - v.sizeBytes) : 0ull;
            if (entryCount > 0u) --entryCount;
            v = LruIovaEntry {};
            ++evictions;
        }

        if (outEvictedCount) *outEvictedCount = evCount;
        if (usedBytes + sizeBytes > maxBytes || entryCount >= kLruIovaMaxEntries) {
            return kLruIovaMaxEntries;
        }

        for (uint32_t i = 0u; i < kLruIovaMaxEntries; ++i) {
            if (!entries[i].inUse) {
                entries[i] = LruIovaEntry {
                    /*inUse=*/true,
                    /*pendingEvict=*/false,
                    boKey,
                    mdKey,
                    sizeBytes,
                    s3Epoch,
                    ++tick,
                    /*pinnedCount=*/1u,
                    payload,
                };
                usedBytes += sizeBytes;
                ++entryCount;
                return i;
            }
        }
        return kLruIovaMaxEntries;
    }

    // Invalidate all entries matching boKey (on BO destroy / resource free).
    // If evictedOut is full (or null), unextracted entries stay intact with
    // pendingEvict=true so a subsequent batch call drains them with zero leaks.
    uint32_t invalidate_bo(uint64_t boKey, void **evictedOut, uint32_t evictedCap) {
        if (boKey == 0ull) return 0u;
        uint32_t evCount = 0u;
        for (uint32_t i = 0u; i < kLruIovaMaxEntries; ++i) {
            LruIovaEntry &e = entries[i];
            if (!e.inUse || e.boKey != boKey) continue;
            if (e.pinnedCount == 0u) {
                if (!evictedOut || evCount >= evictedCap) {
                    e.pendingEvict = true;
                    e.lastUseTick  = 0ull;
                    continue;
                }
                evictedOut[evCount++] = e.payload;
                usedBytes = (usedBytes >= e.sizeBytes) ? (usedBytes - e.sizeBytes) : 0ull;
                if (entryCount > 0u) --entryCount;
                e = LruIovaEntry {};
                ++evictions;
            } else {
                e.pendingEvict = true;
            }
        }
        return evCount;
    }

    // S3 suspend / shutdown eviction: optionally bump s3Epoch and extract up to
    // evictedCap unpinned entries (marking any still-pinned or overflow entries
    // pendingEvict so they drain cleanly without leaking payloads).
    uint32_t evict_all_for_s3(void **evictedOut, uint32_t evictedCap, bool bumpEpoch = true) {
        if (bumpEpoch) ++s3Epoch;
        uint32_t evCount = 0u;
        for (uint32_t i = 0u; i < kLruIovaMaxEntries; ++i) {
            LruIovaEntry &e = entries[i];
            if (!e.inUse) continue;
            if (e.pinnedCount == 0u) {
                if (!evictedOut || evCount >= evictedCap) {
                    e.pendingEvict = true;
                    e.lastUseTick  = 0ull;
                    continue;
                }
                evictedOut[evCount++] = e.payload;
                usedBytes = (usedBytes >= e.sizeBytes) ? (usedBytes - e.sizeBytes) : 0ull;
                if (entryCount > 0u) --entryCount;
                e = LruIovaEntry {};
                ++evictions;
            } else {
                e.pendingEvict = true;
            }
        }
        return evCount;
    }
};

// ---- A/B DMA & Readback Telemetry + Sliding-Window Quantiles ----

struct LatencyWindow {
    uint64_t samples[kLatencySampleCap] {};
    uint32_t count   { 0u };
    uint32_t head    { 0u };
    uint64_t totalNs { 0ull };
    uint64_t ops     { 0ull };

    void reset() {
        memset(samples, 0, sizeof(samples));
        count   = 0u;
        head    = 0u;
        totalNs = 0ull;
        ops     = 0ull;
    }

    void record(uint64_t ns) {
        samples[head] = ns;
        head = (head + 1u) % kLatencySampleCap;
        if (count < kLatencySampleCap) ++count;
        totalNs += ns;
        ++ops;
    }

    void quantiles(uint64_t *outP50, uint64_t *outP95) const {
        if (outP50) *outP50 = 0ull;
        if (outP95) *outP95 = 0ull;
        if (count == 0u) return;
        // Exact order-statistic selection over <= 256 samples with zero stack array
        // (breaks ties by sample index, producing identical results to sorting).
        auto nth = [&](uint32_t targetRank) -> uint64_t {
            for (uint32_t i = 0u; i < count; ++i) {
                const uint64_t v = samples[i];
                uint32_t rank = 0u;
                for (uint32_t j = 0u; j < count; ++j) {
                    if (samples[j] < v || (samples[j] == v && j < i)) ++rank;
                }
                if (rank == targetRank) return v;
            }
            return 0ull;
        };
        if (outP50) *outP50 = nth((count - 1u) / 2u);
        if (outP95) *outP95 = nth(((count - 1u) * 95u) / 100u);
    }
};

struct DmaTelemetrySnapshot {
    uint32_t dmaMapperActive     { 0u };
    uint32_t iommuDomainBound    { 0u };
    uint32_t iommuMode           { 0u };
    uint32_t s3Epoch             { 0u };
    uint64_t activeMappings      { 0ull };
    uint64_t activeMappedBytes   { 0ull };
    uint64_t quarantinedMappings { 0ull };
    uint64_t quarantinedBytes    { 0ull };
    uint64_t readbackCount       { 0ull };
    uint64_t readbackFail        { 0ull };
    uint64_t directIovaCount     { 0ull };
    uint64_t bounceFallbackCount { 0ull };
    uint64_t sdmaCopyNsTotal     { 0ull };
    uint64_t sdmaCopyP50Ns       { 0ull };
    uint64_t sdmaCopyP95Ns       { 0ull };
    uint64_t cpuCopyNsTotal      { 0ull };
    uint64_t cpuCopyP50Ns        { 0ull };
    uint64_t cpuCopyP95Ns        { 0ull };
    uint64_t tlbFlushCount       { 0ull };
    uint64_t tlbFlushSkipped     { 0ull };
    uint64_t vmFaultCount        { 0ull };
    uint64_t lruHits             { 0ull };
    uint64_t lruMisses           { 0ull };
    uint64_t lruEvictions        { 0ull };
    uint64_t lruCachedBytes      { 0ull };
    uint32_t lruCachedEntries    { 0u };
    uint32_t gartSlotsTotal      { 0u };
    uint32_t gartSlotsInUse      { 0u };
};

// Pack dmastat pages (each page fills out[0..7] for GarnetDriverDiag action 117):
//   page 0: flags/mode, activeMappings, readbackCount, readbackFail, directIovaCount, bounceFallbackCount, tlbFlushCount, vmFaultCount
//   page 1: sdmaCopyNsTotal, sdmaCopyP50Ns, sdmaCopyP95Ns, cpuCopyNsTotal, cpuCopyP50Ns, cpuCopyP95Ns, tlbFlushSkipped, s3Epoch
//   page 2: lruHits, lruMisses, lruEvictions, lruCachedBytes, (lruCachedEntries | (gartSlotsTotal<<16) | (gartSlotsInUse<<32)), activeMappedBytes, quarantinedMappings, quarantinedBytes
inline bool pack_dmastat_page(const DmaTelemetrySnapshot &st, uint64_t page, uint64_t out[8]) {
    if (!out) return false;
    for (uint32_t i = 0u; i < 8u; ++i) out[i] = 0ull;
    if (page == 0ull) {
        out[0] = (static_cast<uint64_t>(st.dmaMapperActive & 1u)) |
                 (static_cast<uint64_t>(st.iommuDomainBound & 1u) << 1u) |
                 (static_cast<uint64_t>(st.iommuMode & 0xFFu) << 8u);
        out[1] = st.activeMappings;
        out[2] = st.readbackCount;
        out[3] = st.readbackFail;
        out[4] = st.directIovaCount;
        out[5] = st.bounceFallbackCount;
        out[6] = st.tlbFlushCount;
        out[7] = st.vmFaultCount;
        return true;
    }
    if (page == 1ull) {
        out[0] = st.sdmaCopyNsTotal;
        out[1] = st.sdmaCopyP50Ns;
        out[2] = st.sdmaCopyP95Ns;
        out[3] = st.cpuCopyNsTotal;
        out[4] = st.cpuCopyP50Ns;
        out[5] = st.cpuCopyP95Ns;
        out[6] = st.tlbFlushSkipped;
        out[7] = st.s3Epoch;
        return true;
    }
    if (page == 2ull) {
        out[0] = st.lruHits;
        out[1] = st.lruMisses;
        out[2] = st.lruEvictions;
        out[3] = st.lruCachedBytes;
        out[4] = static_cast<uint64_t>(st.lruCachedEntries & 0xFFFFu) |
                 (static_cast<uint64_t>(st.gartSlotsTotal & 0xFFFFu) << 16u) |
                 (static_cast<uint64_t>(st.gartSlotsInUse & 0xFFFFu) << 32u);
        out[5] = st.activeMappedBytes;
        out[6] = st.quarantinedMappings;
        out[7] = st.quarantinedBytes;
        return true;
    }
    return false;
}

} // namespace garnet_dma
