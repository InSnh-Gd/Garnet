// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_gpuvm_shadow_pure.h: Freestanding, strictly bounded Host-RAM mirror
// for 4-level GFX12 GPUVM page-table blocks (16 KiB = 4 x 4 KiB pages each).
//
// Eliminates uncached BAR0 WC VRAM reads in PtMem::rd() on map/unmap/replace/
// split/rollback paths while keeping VRAM and Host-RAM shadow bit-identical.
// Zero FP/SSE, zero dynamic containers, zero static destructors; degrades
// cleanly to direct BAR0 reads on host-RAM OOM or cap exhaustion.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace rdna4native { namespace s1c {

constexpr uint32_t kPtShadowPageBytes       = 4096u;
constexpr uint32_t kPtShadowBlockPages      = 4u;
constexpr uint32_t kPtShadowBlockBytes      = kPtShadowPageBytes * kPtShadowBlockPages; // 16 KiB
constexpr uint32_t kPtShadowEntriesPerPage  = 512u;
constexpr uint32_t kPtShadowEntriesPerBlock = kPtShadowEntriesPerPage * kPtShadowBlockPages; // 2048
constexpr uint32_t kPtShadowMaxSlots        = 14336u; // matches kArenaReserve (2048 * 7)
constexpr uint32_t kPtShadowDefaultCapBlocks = 4096u; // 64 MiB max Host RAM (matches kPtGlobalCapMax)
constexpr uint32_t kPtShadowHashSize        = 16384u; // power of 2 (> kPtShadowMaxSlots)
constexpr uint16_t kPtShadowHashEmpty       = 0xFFFFu;

static_assert((kPtShadowHashSize & (kPtShadowHashSize - 1u)) == 0u,
              "PtShadowPool hash table size must be a power of two");
static_assert(kPtShadowMaxSlots < kPtShadowHashEmpty,
              "PtShadowPool slot indices must stay below kPtShadowHashEmpty");

// Default-ON with garnet-pt-shadow=0 triage kill-switch.
constexpr bool pt_shadow_boot_enabled(bool present, uint32_t val) {
    return !present || val != 0u;
}

struct PtShadowAllocOps {
    void *(*alloc_block)(void *ctx, size_t bytes);
    void  (*free_block)(void *ctx, void *ptr, size_t bytes);
    void *ctx;
};

struct PtShadowSlot {
    uint64_t  basePa;
    uint64_t *data;
};

struct PtShadowPool {
    PtShadowSlot     slots[kPtShadowMaxSlots];
    uint16_t         hash[kPtShadowHashSize];
    PtShadowAllocOps ops;
    uint32_t         maxBlocks;
    uint32_t         activeBlocks;
    uint32_t         peakBlocks;
    uint64_t         allocFailures;
    mutable uint64_t rdHits;
    mutable uint64_t rdFallbacks;
    uint64_t         wrMirrored;
    bool             initialized;

    static constexpr uint32_t hash_key(uint64_t basePa) {
        uint64_t x = basePa >> 14;
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33;
        return static_cast<uint32_t>(x) & (kPtShadowHashSize - 1u);
    }

    void init(PtShadowAllocOps allocOps, uint32_t capBlocks = kPtShadowDefaultCapBlocks) {
        for (uint32_t i = 0u; i < kPtShadowMaxSlots; ++i) {
            slots[i].basePa = 0ull;
            slots[i].data   = nullptr;
        }
        for (uint32_t i = 0u; i < kPtShadowHashSize; ++i) {
            hash[i] = kPtShadowHashEmpty;
        }
        ops           = allocOps;
        maxBlocks     = (capBlocks > kPtShadowMaxSlots) ? kPtShadowMaxSlots : capBlocks;
        activeBlocks  = 0u;
        peakBlocks    = 0u;
        allocFailures = 0ull;
        rdHits        = 0ull;
        rdFallbacks   = 0ull;
        wrMirrored    = 0ull;
        initialized   = true;
    }

    void destroy() {
        if (initialized) {
            for (uint32_t i = 0u; i < kPtShadowMaxSlots; ++i) {
                if (slots[i].data != nullptr) {
                    if (ops.free_block != nullptr) {
                        ops.free_block(ops.ctx, slots[i].data, kPtShadowBlockBytes);
                    }
                    slots[i].data   = nullptr;
                    slots[i].basePa = 0ull;
                }
            }
        }
        for (uint32_t i = 0u; i < kPtShadowHashSize; ++i) {
            hash[i] = kPtShadowHashEmpty;
        }
        activeBlocks = 0u;
        initialized  = false;
    }

    void hash_insert(uint16_t bIdx, uint64_t basePa) {
        constexpr uint32_t kMask = kPtShadowHashSize - 1u;
        uint32_t pos = hash_key(basePa);
        for (uint32_t probe = 0u; probe < kPtShadowHashSize; ++probe) {
            const uint16_t cur = hash[pos];
            if (cur == kPtShadowHashEmpty || cur == bIdx) {
                hash[pos] = bIdx;
                return;
            }
            pos = (pos + 1u) & kMask;
        }
    }

    // Backward-shift deletion preserves O(1) linear probing with zero tombstones.
    void hash_remove(uint16_t bIdx, uint64_t basePa) {
        constexpr uint32_t kMask = kPtShadowHashSize - 1u;
        uint32_t pos = hash_key(basePa);
        bool found = false;
        for (uint32_t probe = 0u; probe < kPtShadowHashSize; ++probe) {
            const uint16_t cur = hash[pos];
            if (cur == kPtShadowHashEmpty) return;
            if (cur == bIdx) {
                found = true;
                break;
            }
            pos = (pos + 1u) & kMask;
        }
        if (!found) return;

        uint32_t hole = pos;
        hash[hole] = kPtShadowHashEmpty;
        uint32_t cur = (hole + 1u) & kMask;
        for (uint32_t step = 0u; step < kPtShadowHashSize; ++step) {
            const uint16_t cand = hash[cur];
            if (cand == kPtShadowHashEmpty) break;
            if (cand < kPtShadowMaxSlots) {
                const uint32_t home     = hash_key(slots[cand].basePa);
                const uint32_t distCur  = (cur - home) & kMask;
                const uint32_t distHole = (hole - home) & kMask;
                if (distHole < distCur) {
                    hash[hole] = cand;
                    hash[cur]  = kPtShadowHashEmpty;
                    hole = cur;
                }
            }
            cur = (cur + 1u) & kMask;
        }
    }

    // Ensure a 16 KiB Host-RAM mirror exists for block index bIdx at 16 KiB-aligned basePa.
    // Returns false on OOM, cap exhaustion, or misaligned basePa (caller falls back to BAR0).
    bool ensure_slot(uint16_t bIdx, uint64_t basePa) {
        if (!initialized || bIdx >= kPtShadowMaxSlots || basePa == 0ull ||
            (basePa & (kPtShadowBlockBytes - 1ull)) != 0ull) {
            return false;
        }
        PtShadowSlot &sl = slots[bIdx];
        if (sl.data != nullptr) {
            if (sl.basePa != basePa) {
                hash_remove(bIdx, sl.basePa);
                sl.basePa = basePa;
                hash_insert(bIdx, basePa);
                memset(sl.data, 0, kPtShadowBlockBytes);
            }
            return true;
        }
        if (activeBlocks >= maxBlocks || ops.alloc_block == nullptr) {
            ++allocFailures;
            return false;
        }
        void *mem = ops.alloc_block(ops.ctx, kPtShadowBlockBytes);
        if (mem == nullptr) {
            ++allocFailures;
            return false;
        }
        memset(mem, 0, kPtShadowBlockBytes);
        sl.basePa = basePa;
        sl.data   = static_cast<uint64_t *>(mem);
        hash_insert(bIdx, basePa);
        ++activeBlocks;
        if (activeBlocks > peakBlocks) peakBlocks = activeBlocks;
        return true;
    }

    void zero_page(uint16_t bIdx, uint32_t pageIdx, uint64_t expectedPagePa) {
        if (!initialized || bIdx >= kPtShadowMaxSlots || pageIdx >= kPtShadowBlockPages) return;
        PtShadowSlot &sl = slots[bIdx];
        if (sl.data == nullptr) return;
        const uint64_t pagePa = sl.basePa + static_cast<uint64_t>(pageIdx) * kPtShadowPageBytes;
        if (pagePa != expectedPagePa) return;
        memset(sl.data + static_cast<size_t>(pageIdx) * kPtShadowEntriesPerPage, 0, kPtShadowPageBytes);
    }

    void release_slot(uint16_t bIdx) {
        if (!initialized || bIdx >= kPtShadowMaxSlots) return;
        PtShadowSlot &sl = slots[bIdx];
        if (sl.data == nullptr) return;
        hash_remove(bIdx, sl.basePa);
        if (ops.free_block != nullptr) {
            ops.free_block(ops.ctx, sl.data, kPtShadowBlockBytes);
        }
        sl.data   = nullptr;
        sl.basePa = 0ull;
        if (activeBlocks > 0u) --activeBlocks;
    }

    uint64_t *find_block(uint64_t pagePa, uint64_t *outBasePa) const {
        if (!initialized || (pagePa & (kPtShadowPageBytes - 1ull)) != 0ull) return nullptr;
        const uint64_t basePa = pagePa & ~static_cast<uint64_t>(kPtShadowBlockBytes - 1ull);
        constexpr uint32_t kMask = kPtShadowHashSize - 1u;
        uint32_t pos = hash_key(basePa);
        for (uint32_t probe = 0u; probe < kPtShadowHashSize; ++probe) {
            const uint16_t bIdx = hash[pos];
            if (bIdx == kPtShadowHashEmpty) return nullptr;
            if (bIdx < kPtShadowMaxSlots &&
                slots[bIdx].basePa == basePa &&
                slots[bIdx].data != nullptr) {
                if (outBasePa) *outBasePa = basePa;
                return slots[bIdx].data;
            }
            pos = (pos + 1u) & kMask;
        }
        return nullptr;
    }

    // Refresh a shadowed 16 KiB block from a Host-RAM S3 restore buffer (zero BAR0 reads).
    bool sync_block_from_host(uint64_t basePa, const void *hostSrc, uint64_t sizeBytes) {
        if (!initialized || hostSrc == nullptr || sizeBytes != kPtShadowBlockBytes) return false;
        uint64_t foundBase = 0ull;
        uint64_t *dst = find_block(basePa, &foundBase);
        if (dst == nullptr || foundBase != basePa) return false;
        memcpy(dst, hostSrc, kPtShadowBlockBytes);
        return true;
    }

    // Re-read all shadowed blocks from VRAM (diagnostic or external VRAM restore recovery).
    template <class Read64Fn>
    uint32_t resync_from_vram(Read64Fn &&read64) {
        if (!initialized) return 0u;
        uint32_t count = 0u;
        for (uint32_t i = 0u; i < kPtShadowMaxSlots; ++i) {
            if (slots[i].data == nullptr) continue;
            const uint64_t basePa = slots[i].basePa;
            uint64_t *dst = slots[i].data;
            for (uint32_t e = 0u; e < kPtShadowEntriesPerBlock; ++e) {
                dst[e] = read64(basePa + static_cast<uint64_t>(e) * 8ull);
            }
            ++count;
        }
        return count;
    }

    // Diagnostic audit: count PTE/PDE mismatches between Host-RAM shadow and VRAM.
    template <class Read64Fn>
    uint64_t verify_against_vram(Read64Fn &&read64) const {
        if (!initialized) return 0ull;
        uint64_t mismatches = 0ull;
        for (uint32_t i = 0u; i < kPtShadowMaxSlots; ++i) {
            if (slots[i].data == nullptr) continue;
            const uint64_t basePa = slots[i].basePa;
            const uint64_t *src = slots[i].data;
            for (uint32_t e = 0u; e < kPtShadowEntriesPerBlock; ++e) {
                if (src[e] != read64(basePa + static_cast<uint64_t>(e) * 8ull)) {
                    ++mismatches;
                }
            }
        }
        return mismatches;
    }
};

#ifdef KERNEL
extern PtShadowPool *gPtShadowPool;

static inline PtShadowPool *pt_shadow_active() {
    return __atomic_load_n(&gPtShadowPool, __ATOMIC_ACQUIRE);
}
#else
inline PtShadowPool *&pt_shadow_host_slot() {
    static PtShadowPool *pool = nullptr;
    return pool;
}

static inline PtShadowPool *pt_shadow_active() {
    return pt_shadow_host_slot();
}

static inline void pt_shadow_set_active(PtShadowPool *pool) {
    pt_shadow_host_slot() = pool;
}
#endif

} } // namespace rdna4native::s1c
