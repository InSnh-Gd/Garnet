// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Placement Heap VRAM Slab Pool (deterministic O(1) power-of-two buckets from
// 4 KiB to 64 MiB backed by 3-level bitmaps) and <4 GiB Low-VA Allocator
// ([0x0010_0000 .. 0xF000_0000)) for 32-bit/low-VA buffers such as NullMoth
// DAISY placement heaps. All state is caller-owned with no dynamic allocation.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace garnet::v030 {

// Power-of-two slab bucket range: 4 KiB (2^12) .. 64 MiB (2^26).
constexpr uint32_t kSlabMinShift                = 12u;
constexpr uint32_t kSlabMaxShift                = 26u;
constexpr uint64_t kSlabMinBytes                = 1ull << kSlabMinShift;
constexpr uint64_t kSlabMaxBytes                = 1ull << kSlabMaxShift;
constexpr uint32_t kNumSlabBuckets              = (kSlabMaxShift - kSlabMinShift) + 1u;
constexpr uint64_t kPlacementSlabThresholdBytes = 16ull << 20;

// Explicit <4 GiB virtual address reservation window for 32-bit/low-VA buffers.
constexpr uint64_t kLowVaWindowBase   = 0x00100000ull;
constexpr uint64_t kLowVaWindowLimit  = 0xF0000000ull;
constexpr uint64_t kHighVaMinBase     = 0x100000000ull;
constexpr uint64_t kGpuVaCanonicalEnd = 0x0001000000000000ull;
constexpr uint64_t kLowVaPageSize     = 4096ull;

enum class AllocStatus : uint32_t {
    kOk = 0u,
    kNotInitialized,
    kInvalidArg,
    kTooLarge,
    kOutOfMemory,
    kOverlap,
    kDoubleFree,
    kInvalidHandle,
};

inline const char *alloc_status_name(AllocStatus s) {
    switch (s) {
    case AllocStatus::kOk:             return "ok";
    case AllocStatus::kNotInitialized: return "not-initialized";
    case AllocStatus::kInvalidArg:     return "invalid-arg";
    case AllocStatus::kTooLarge:       return "too-large";
    case AllocStatus::kOutOfMemory:    return "out-of-memory";
    case AllocStatus::kOverlap:        return "overlap";
    case AllocStatus::kDoubleFree:     return "double-free";
    case AllocStatus::kInvalidHandle:  return "invalid-handle";
    }
    return "unknown";
}

namespace detail {

constexpr bool is_pow2_u64(uint64_t v) {
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

inline uint32_t ctz_u64(uint64_t v) {
    return static_cast<uint32_t>(__builtin_ctzll(v));
}

inline uint32_t clz_u64(uint64_t v) {
    return static_cast<uint32_t>(__builtin_clzll(v));
}

inline uint32_t ceil_log2_u64(uint64_t v) {
    if (v <= 1ull) return 0u;
    return 64u - clz_u64(v - 1ull);
}

constexpr bool align_up_u64(uint64_t v, uint64_t align, uint64_t &out) {
    if (!is_pow2_u64(align)) return false;
    const uint64_t mask = align - 1ull;
    if (v > (~0ull - mask)) return false;
    out = (v + mask) & ~mask;
    return true;
}

// Integer basis points (0..10000) without floating point or uint64 overflow.
constexpr uint32_t ratio_bps_u64(uint64_t num, uint64_t den) {
    if (den == 0ull || num == 0ull) return 0u;
    if (num >= den) return 10000u;
    if (num <= (~0ull / 10000ull)) {
        return static_cast<uint32_t>((num * 10000ull) / den);
    }
    const uint64_t sNum = num >> 14;
    const uint64_t sDen = den >> 14;
    return sDen != 0ull ? static_cast<uint32_t>((sNum * 10000ull) / sDen) : 0u;
}

} // namespace detail

constexpr bool is_low_va_window_range(uint64_t va, uint64_t size) {
    return size != 0ull &&
           va >= kLowVaWindowBase &&
           va < kLowVaWindowLimit &&
           size <= (kLowVaWindowLimit - va);
}

// Verifies 64-bit GPU VA allocations stay strictly >= 4 GiB and inside canonical
// 48-bit GPU VA space so they never encroach on the <4 GiB low-VA heap window.
constexpr bool is_high64_va_range(uint64_t va, uint64_t size) {
    return size != 0ull &&
           va >= kHighVaMinBase &&
           va < kGpuVaCanonicalEnd &&
           size <= (kGpuVaCanonicalEnd - va);
}

constexpr bool should_route_placement_to_slab(uint64_t requestedBytes,
                                              uint64_t thresholdBytes = kPlacementSlabThresholdBytes) {
    return requestedBytes != 0ull && requestedBytes <= thresholdBytes && requestedBytes <= kSlabMaxBytes;
}

struct SlabAllocation {
    uint64_t gpuVa           { 0ull };
    uint64_t requestedBytes  { 0ull };
    uint64_t allocatedBytes  { 0ull };
    uint32_t chunkIdx        { 0u };
    uint32_t slotIdx         { 0u };
    uint32_t chunkGeneration { 0u };
    uint32_t slotGeneration  { 0u };
    uint8_t  bucketIdx       { 0u };
    uint8_t  valid           { 0u };
};

struct SlabBucketStats {
    uint64_t blockBytes   { 0ull };
    uint32_t liveCount    { 0u };
    uint32_t peakCount    { 0u };
    uint32_t activeChunks { 0u };
    uint64_t totalAllocs  { 0ull };
    uint64_t totalFrees   { 0ull };
};

struct SlabTelemetry {
    uint64_t        arenaBytes              { 0ull };
    uint64_t        chunkBytes              { 0ull };
    uint32_t        totalChunks             { 0u };
    uint32_t        activeChunks            { 0u };
    uint32_t        peakActiveChunks        { 0u };
    uint32_t        liveAllocations         { 0u };
    uint32_t        peakLiveAllocations     { 0u };
    uint64_t        totalAllocs             { 0ull };
    uint64_t        totalFrees              { 0ull };
    uint64_t        oomRejects              { 0ull };
    uint64_t        doubleFreeRejects       { 0ull };
    uint64_t        invalidFreeRejects      { 0ull };
    uint64_t        requestedBytesLive      { 0ull };
    uint64_t        allocatedBytesLive      { 0ull };
    uint64_t        committedChunkBytes     { 0ull };
    uint64_t        peakRequestedBytes      { 0ull };
    uint64_t        peakAllocatedBytes      { 0ull };
    uint64_t        peakCommittedChunkBytes { 0ull };
    uint64_t        internalFragBytes       { 0ull };
    uint64_t        chunkSlackBytes         { 0ull };
    uint32_t        internalFragBps         { 0u };
    uint32_t        chunkSlackBps           { 0u };
    SlabBucketStats buckets[kNumSlabBuckets] {};
};

// Fixed-capacity power-of-two VRAM slab allocator.
// Each chunk uses a 3-level free bitmap (L2 -> L1 -> L0) and per-slot
// generations, giving O(1) alloc/free across 4 KiB..64 MiB buckets with full
// chunk recycling and ABA-safe double-free detection even after slot reuse.
template <uint32_t MaxChunks = 32u, uint32_t MaxChunkShift = kSlabMaxShift>
class VramSlabPoolT {
    static_assert(MaxChunks > 0u && MaxChunks <= 256u, "MaxChunks out of sane static range");
    static_assert(MaxChunkShift >= kSlabMinShift && MaxChunkShift <= kSlabMaxShift,
                  "MaxChunkShift must be within 4 KiB..64 MiB");

    static constexpr uint32_t kInvalidChunk     = 0xFFFFFFFFu;
    static constexpr uint64_t kMaxChunkBytes    = 1ull << MaxChunkShift;
    static constexpr uint32_t kMaxSlotsPerChunk = 1u << (MaxChunkShift - kSlabMinShift);
    static constexpr uint32_t kL0Words          = (kMaxSlotsPerChunk + 63u) / 64u;
    static constexpr uint32_t kL1Words          = (kL0Words + 63u) / 64u;

    struct Chunk {
        uint64_t l0[kL0Words] {};
        uint64_t l1[kL1Words] {};
        uint32_t slotGen[kMaxSlotsPerChunk] {};
        uint32_t l2         { 0u };
        uint32_t generation { 0u };
        uint32_t totalSlots { 0u };
        uint32_t usedSlots  { 0u };
        uint32_t prevChunk  { kInvalidChunk };
        uint32_t nextChunk  { kInvalidChunk };
        uint8_t  bucketIdx  { 0u };
        bool     active     { false };
        bool     inList     { false };
    };

public:
    AllocStatus init(uint64_t arenaBase, uint64_t arenaSize,
                     uint64_t chunkBytes = kMaxChunkBytes) {
        reset();
        if (!detail::is_pow2_u64(chunkBytes) ||
            chunkBytes < kSlabMinBytes || chunkBytes > kMaxChunkBytes) {
            return AllocStatus::kInvalidArg;
        }
        if (arenaSize < chunkBytes || (arenaSize % chunkBytes) != 0ull) {
            return AllocStatus::kInvalidArg;
        }
        if (arenaBase > (~0ull - arenaSize) || (arenaBase & (chunkBytes - 1ull)) != 0ull) {
            return AllocStatus::kInvalidArg;
        }
        const uint64_t chunks = arenaSize / chunkBytes;
        if (chunks == 0ull || chunks > MaxChunks) {
            return AllocStatus::kInvalidArg;
        }

        arenaBase_   = arenaBase;
        arenaSize_   = arenaSize;
        chunkBytes_  = chunkBytes;
        chunkShift_  = detail::ctz_u64(chunkBytes);
        totalChunks_ = static_cast<uint32_t>(chunks);
        initialized_ = true;

        // Push in descending order so chunk 0 is dispensed first.
        freeChunkTop_ = totalChunks_;
        for (uint32_t i = 0u; i < totalChunks_; ++i) {
            freeChunkStack_[i] = totalChunks_ - 1u - i;
            chunks_[i].generation = 0u;
        }
        for (uint32_t b = 0u; b < kNumSlabBuckets; ++b) {
            bucketHead_[b] = kInvalidChunk;
            bucketStats_[b] = SlabBucketStats {};
            bucketStats_[b].blockBytes = 1ull << (kSlabMinShift + b);
        }
        return AllocStatus::kOk;
    }

    void reset() {
        initialized_  = false;
        arenaBase_    = 0ull;
        arenaSize_    = 0ull;
        chunkBytes_   = 0ull;
        chunkShift_   = 0u;
        totalChunks_  = 0u;
        freeChunkTop_ = 0u;
        for (uint32_t i = 0u; i < MaxChunks; ++i) {
            Chunk &c = chunks_[i];
            for (uint32_t w = 0u; w < kL0Words; ++w) c.l0[w] = 0ull;
            for (uint32_t w = 0u; w < kL1Words; ++w) c.l1[w] = 0ull;
            for (uint32_t s = 0u; s < kMaxSlotsPerChunk; ++s) c.slotGen[s] = 0u;
            c.l2         = 0u;
            c.generation = 0u;
            c.totalSlots = 0u;
            c.usedSlots  = 0u;
            c.prevChunk  = kInvalidChunk;
            c.nextChunk  = kInvalidChunk;
            c.bucketIdx  = 0u;
            c.active     = false;
            c.inList     = false;
            freeChunkStack_[i] = 0u;
        }
        for (uint32_t b = 0u; b < kNumSlabBuckets; ++b) {
            bucketHead_[b] = kInvalidChunk;
            bucketStats_[b] = SlabBucketStats {};
        }
        activeChunks_            = 0u;
        peakActiveChunks_        = 0u;
        liveAllocations_         = 0u;
        peakLiveAllocations_     = 0u;
        totalAllocs_             = 0ull;
        totalFrees_              = 0ull;
        oomRejects_              = 0ull;
        doubleFreeRejects_       = 0ull;
        invalidFreeRejects_      = 0ull;
        requestedBytesLive_      = 0ull;
        allocatedBytesLive_      = 0ull;
        committedChunkBytes_     = 0ull;
        peakRequestedBytes_      = 0ull;
        peakAllocatedBytes_      = 0ull;
        peakCommittedChunkBytes_ = 0ull;
    }

    bool isInitialized() const { return initialized_; }

    AllocStatus alloc(uint64_t size, uint64_t alignment, SlabAllocation &out) {
        out = SlabAllocation {};
        if (!initialized_) return AllocStatus::kNotInitialized;
        if (size == 0ull || (alignment != 0ull && !detail::is_pow2_u64(alignment))) {
            return AllocStatus::kInvalidArg;
        }
        const uint64_t effAlign = alignment < kSlabMinBytes ? kSlabMinBytes : alignment;
        if (size > chunkBytes_ || effAlign > chunkBytes_) {
            return AllocStatus::kTooLarge;
        }

        uint32_t shift = detail::ceil_log2_u64(size);
        if (shift < kSlabMinShift) shift = kSlabMinShift;
        const uint32_t alignShift = detail::ctz_u64(effAlign);
        if (alignShift > shift) shift = alignShift;
        if (shift > chunkShift_ || shift > kSlabMaxShift) {
            return AllocStatus::kTooLarge;
        }

        const uint32_t bucketIdx = shift - kSlabMinShift;
        uint32_t chunkIdx = bucketHead_[bucketIdx];
        if (chunkIdx == kInvalidChunk) {
            if (freeChunkTop_ == 0u) {
                ++oomRejects_;
                return AllocStatus::kOutOfMemory;
            }
            chunkIdx = freeChunkStack_[--freeChunkTop_];
            activateChunk(chunkIdx, bucketIdx, shift);
        }

        Chunk &c = chunks_[chunkIdx];
        const uint32_t w2    = detail::ctz_u64(c.l2);
        const uint32_t w1    = detail::ctz_u64(c.l1[w2]);
        const uint32_t l0Idx = (w2 << 6) | w1;
        const uint32_t bit   = detail::ctz_u64(c.l0[l0Idx]);
        const uint32_t slot  = (l0Idx << 6) | bit;

        c.l0[l0Idx] &= ~(1ull << bit);
        if (c.l0[l0Idx] == 0ull) {
            c.l1[w2] &= ~(1ull << w1);
            if (c.l1[w2] == 0ull) {
                c.l2 &= ~(1u << w2);
            }
        }
        ++c.usedSlots;
        if (c.usedSlots == c.totalSlots) {
            unlinkChunk(bucketIdx, chunkIdx);
        }

        const uint32_t nextSlotGen =
            (c.slotGen[slot] == 0xFFFFFFFFu) ? 1u : (c.slotGen[slot] + 1u);
        c.slotGen[slot] = nextSlotGen;

        const uint64_t blockBytes = 1ull << shift;
        out.gpuVa           = arenaBase_ + (static_cast<uint64_t>(chunkIdx) << chunkShift_) +
                              (static_cast<uint64_t>(slot) << shift);
        out.requestedBytes  = size;
        out.allocatedBytes  = blockBytes;
        out.chunkIdx        = chunkIdx;
        out.slotIdx         = slot;
        out.chunkGeneration = c.generation;
        out.slotGeneration  = nextSlotGen;
        out.bucketIdx       = static_cast<uint8_t>(bucketIdx);
        out.valid           = 1u;

        ++liveAllocations_;
        if (liveAllocations_ > peakLiveAllocations_) peakLiveAllocations_ = liveAllocations_;
        ++totalAllocs_;
        requestedBytesLive_ += size;
        allocatedBytesLive_ += blockBytes;
        if (requestedBytesLive_ > peakRequestedBytes_) peakRequestedBytes_ = requestedBytesLive_;
        if (allocatedBytesLive_ > peakAllocatedBytes_) peakAllocatedBytes_ = allocatedBytesLive_;

        SlabBucketStats &bs = bucketStats_[bucketIdx];
        ++bs.liveCount;
        if (bs.liveCount > bs.peakCount) bs.peakCount = bs.liveCount;
        ++bs.totalAllocs;
        return AllocStatus::kOk;
    }

    AllocStatus free(const SlabAllocation &a) {
        if (!initialized_) return AllocStatus::kNotInitialized;
        if (!a.valid || a.chunkIdx >= totalChunks_ || a.bucketIdx >= kNumSlabBuckets ||
            a.chunkGeneration == 0u || a.slotGeneration == 0u) {
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }

        const uint32_t shift = kSlabMinShift + a.bucketIdx;
        if (shift > chunkShift_) {
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }
        const uint64_t blockBytes    = 1ull << shift;
        const uint32_t slotsPerChunk = 1u << (chunkShift_ - shift);
        if (a.allocatedBytes != blockBytes || a.requestedBytes == 0ull ||
            a.requestedBytes > blockBytes || a.slotIdx >= slotsPerChunk) {
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }

        const uint64_t expectedVa = arenaBase_ +
                                    (static_cast<uint64_t>(a.chunkIdx) << chunkShift_) +
                                    (static_cast<uint64_t>(a.slotIdx) << shift);
        if (a.gpuVa != expectedVa) {
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }

        Chunk &c = chunks_[a.chunkIdx];
        if (c.active && c.generation == a.chunkGeneration && c.bucketIdx != a.bucketIdx) {
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }
        if (!c.active || c.generation != a.chunkGeneration) {
            // A recycled/freed chunk has generation >= the handle's generation.
            if (a.chunkGeneration <= c.generation) {
                ++doubleFreeRejects_;
                return AllocStatus::kDoubleFree;
            }
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }

        const uint32_t l0Idx = a.slotIdx >> 6;
        const uint32_t bit   = a.slotIdx & 63u;
        const uint64_t mask  = 1ull << bit;
        if ((c.l0[l0Idx] & mask) != 0ull) {
            ++doubleFreeRejects_;
            return AllocStatus::kDoubleFree;
        }
        if (c.slotGen[a.slotIdx] != a.slotGeneration) {
            if (a.slotGeneration < c.slotGen[a.slotIdx]) {
                ++doubleFreeRejects_;
                return AllocStatus::kDoubleFree;
            }
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }

        const bool wasFull = (c.usedSlots == c.totalSlots);
        c.l0[l0Idx] |= mask;
        c.l1[l0Idx >> 6] |= (1ull << (l0Idx & 63u));
        c.l2 |= (1u << (l0Idx >> 6));
        --c.usedSlots;

        --liveAllocations_;
        ++totalFrees_;
        requestedBytesLive_ -= a.requestedBytes;
        allocatedBytesLive_ -= blockBytes;
        --bucketStats_[a.bucketIdx].liveCount;
        ++bucketStats_[a.bucketIdx].totalFrees;

        if (c.usedSlots == 0u) {
            if (!wasFull) unlinkChunk(a.bucketIdx, a.chunkIdx);
            c.active = false;
            freeChunkStack_[freeChunkTop_++] = a.chunkIdx;
            --activeChunks_;
            --bucketStats_[a.bucketIdx].activeChunks;
            committedChunkBytes_ -= chunkBytes_;
        } else if (wasFull) {
            pushChunk(a.bucketIdx, a.chunkIdx);
        }

        return AllocStatus::kOk;
    }

    void telemetryInto(SlabTelemetry &t) const {
        t.arenaBytes              = arenaSize_;
        t.chunkBytes              = chunkBytes_;
        t.totalChunks             = totalChunks_;
        t.activeChunks            = activeChunks_;
        t.peakActiveChunks        = peakActiveChunks_;
        t.liveAllocations         = liveAllocations_;
        t.peakLiveAllocations     = peakLiveAllocations_;
        t.totalAllocs             = totalAllocs_;
        t.totalFrees              = totalFrees_;
        t.oomRejects              = oomRejects_;
        t.doubleFreeRejects       = doubleFreeRejects_;
        t.invalidFreeRejects      = invalidFreeRejects_;
        t.requestedBytesLive      = requestedBytesLive_;
        t.allocatedBytesLive      = allocatedBytesLive_;
        t.committedChunkBytes     = committedChunkBytes_;
        t.peakRequestedBytes      = peakRequestedBytes_;
        t.peakAllocatedBytes      = peakAllocatedBytes_;
        t.peakCommittedChunkBytes = peakCommittedChunkBytes_;
        t.internalFragBytes       = allocatedBytesLive_ >= requestedBytesLive_
                                        ? (allocatedBytesLive_ - requestedBytesLive_)
                                        : 0ull;
        t.chunkSlackBytes         = committedChunkBytes_ >= allocatedBytesLive_
                                        ? (committedChunkBytes_ - allocatedBytesLive_)
                                        : 0ull;
        t.internalFragBps         = detail::ratio_bps_u64(t.internalFragBytes, allocatedBytesLive_);
        t.chunkSlackBps           = detail::ratio_bps_u64(t.chunkSlackBytes, committedChunkBytes_);
        for (uint32_t b = 0u; b < kNumSlabBuckets; ++b) {
            t.buckets[b] = bucketStats_[b];
        }
    }

    SlabTelemetry telemetry() const {
        SlabTelemetry t {};
        telemetryInto(t);
        return t;
    }

    uint64_t arenaBytes() const { return arenaSize_; }
    uint64_t allocatedBytesLive() const { return allocatedBytesLive_; }
    uint64_t doubleFreeRejects() const { return doubleFreeRejects_; }
    uint64_t invalidFreeRejects() const { return invalidFreeRejects_; }

private:
    void activateChunk(uint32_t chunkIdx, uint32_t bucketIdx, uint32_t shift) {
        Chunk &c = chunks_[chunkIdx];
        c.generation = (c.generation == 0xFFFFFFFFu) ? 1u : (c.generation + 1u);
        c.bucketIdx  = static_cast<uint8_t>(bucketIdx);
        c.totalSlots = 1u << (chunkShift_ - shift);
        c.usedSlots  = 0u;
        c.active     = true;
        c.inList     = false;
        c.prevChunk  = kInvalidChunk;
        c.nextChunk  = kInvalidChunk;
        c.l2         = 0u;
        for (uint32_t i = 0u; i < kL1Words; ++i) c.l1[i] = 0ull;

        if (c.totalSlots < 64u) {
            c.l0[0] = (1ull << c.totalSlots) - 1ull;
            c.l1[0] = 1ull;
            c.l2    = 1u;
        } else {
            const uint32_t fullWords = c.totalSlots >> 6;
            for (uint32_t w = 0u; w < fullWords; ++w) {
                c.l0[w] = ~0ull;
                c.l1[w >> 6] |= (1ull << (w & 63u));
                c.l2 |= (1u << (w >> 6));
            }
        }

        pushChunk(bucketIdx, chunkIdx);
        ++activeChunks_;
        if (activeChunks_ > peakActiveChunks_) peakActiveChunks_ = activeChunks_;
        ++bucketStats_[bucketIdx].activeChunks;
        committedChunkBytes_ += chunkBytes_;
        if (committedChunkBytes_ > peakCommittedChunkBytes_) {
            peakCommittedChunkBytes_ = committedChunkBytes_;
        }
    }

    void pushChunk(uint32_t bucketIdx, uint32_t chunkIdx) {
        Chunk &c = chunks_[chunkIdx];
        const uint32_t oldHead = bucketHead_[bucketIdx];
        c.prevChunk = kInvalidChunk;
        c.nextChunk = oldHead;
        c.inList    = true;
        if (oldHead != kInvalidChunk) {
            chunks_[oldHead].prevChunk = chunkIdx;
        }
        bucketHead_[bucketIdx] = chunkIdx;
    }

    void unlinkChunk(uint32_t bucketIdx, uint32_t chunkIdx) {
        Chunk &c = chunks_[chunkIdx];
        if (!c.inList) return;
        if (c.prevChunk != kInvalidChunk) {
            chunks_[c.prevChunk].nextChunk = c.nextChunk;
        } else {
            bucketHead_[bucketIdx] = c.nextChunk;
        }
        if (c.nextChunk != kInvalidChunk) {
            chunks_[c.nextChunk].prevChunk = c.prevChunk;
        }
        c.prevChunk = kInvalidChunk;
        c.nextChunk = kInvalidChunk;
        c.inList    = false;
    }

    bool            initialized_  { false };
    uint64_t        arenaBase_    { 0ull };
    uint64_t        arenaSize_    { 0ull };
    uint64_t        chunkBytes_   { 0ull };
    uint32_t        chunkShift_   { 0u };
    uint32_t        totalChunks_  { 0u };
    uint32_t        freeChunkTop_ { 0u };
    uint32_t        freeChunkStack_[MaxChunks] {};
    uint32_t        bucketHead_[kNumSlabBuckets] {};
    Chunk           chunks_[MaxChunks] {};
    SlabBucketStats bucketStats_[kNumSlabBuckets] {};

    uint32_t activeChunks_            { 0u };
    uint32_t peakActiveChunks_        { 0u };
    uint32_t liveAllocations_         { 0u };
    uint32_t peakLiveAllocations_     { 0u };
    uint64_t totalAllocs_             { 0ull };
    uint64_t totalFrees_              { 0ull };
    uint64_t oomRejects_              { 0ull };
    uint64_t doubleFreeRejects_       { 0ull };
    uint64_t invalidFreeRejects_      { 0ull };
    uint64_t requestedBytesLive_      { 0ull };
    uint64_t allocatedBytesLive_      { 0ull };
    uint64_t committedChunkBytes_     { 0ull };
    uint64_t peakRequestedBytes_      { 0ull };
    uint64_t peakAllocatedBytes_      { 0ull };
    uint64_t peakCommittedChunkBytes_ { 0ull };
};

using VramSlabPool = VramSlabPoolT<32u>;

struct LowVaAllocation {
    uint64_t va             { 0ull };
    uint64_t requestedBytes { 0ull };
    uint64_t size           { 0ull };
    uint32_t slot           { 0u };
    uint32_t generation     { 0u };
    uint8_t  valid          { 0u };
};

struct LowVaTelemetry {
    uint64_t windowBase          { 0ull };
    uint64_t windowLimit         { 0ull };
    uint64_t windowBytes         { 0ull };
    uint64_t usedBytes           { 0ull };
    uint64_t freeBytes           { 0ull };
    uint64_t peakUsedBytes       { 0ull };
    uint64_t largestFreeExtent   { 0ull };
    uint32_t freeExtentCount     { 0u };
    uint32_t liveAllocations     { 0u };
    uint32_t peakLiveAllocations { 0u };
    uint64_t totalAllocs         { 0ull };
    uint64_t totalFrees          { 0ull };
    uint64_t oomRejects          { 0ull };
    uint64_t doubleFreeRejects   { 0ull };
    uint64_t invalidFreeRejects  { 0ull };
    uint32_t fragmentationBps    { 0u };
};

// Best-fit coalescing VA allocator restricted strictly to [0x0010_0000 .. 0xF000_0000).
// Keeping MaxExtents >= MaxAllocs + 1 guarantees free() can never exhaust extent metadata.
template <uint32_t MaxAllocs = 1024u, uint32_t MaxExtents = MaxAllocs + 1u>
class LowVaAllocatorT {
    static_assert(MaxAllocs > 0u, "MaxAllocs must be positive");
    static_assert(MaxExtents >= MaxAllocs + 1u,
                  "MaxExtents must be >= MaxAllocs + 1 so free() never exhausts extent slots");

    struct Extent {
        uint64_t base { 0ull };
        uint64_t size { 0ull };
    };

    struct ActiveSlot {
        uint64_t base           { 0ull };
        uint64_t size           { 0ull };
        uint64_t requestedBytes { 0ull };
        uint32_t generation     { 0u };
        bool     active         { false };
    };

public:
    AllocStatus init(uint64_t windowBase = kLowVaWindowBase,
                     uint64_t windowLimit = kLowVaWindowLimit) {
        reset();
        if (windowBase < kLowVaWindowBase || windowLimit > kLowVaWindowLimit ||
            windowBase >= windowLimit) {
            return AllocStatus::kInvalidArg;
        }
        if ((windowBase & (kLowVaPageSize - 1ull)) != 0ull ||
            (windowLimit & (kLowVaPageSize - 1ull)) != 0ull) {
            return AllocStatus::kInvalidArg;
        }

        windowBase_      = windowBase;
        windowLimit_     = windowLimit;
        windowBytes_     = windowLimit - windowBase;
        freeBytes_       = windowBytes_;
        freeExtents_[0]  = Extent { windowBase_, windowBytes_ };
        freeExtentCount_ = 1u;
        freeSlotTop_     = MaxAllocs;
        for (uint32_t i = 0u; i < MaxAllocs; ++i) {
            freeSlotStack_[i]    = MaxAllocs - 1u - i;
            slots_[i].generation = 0u;
        }
        initialized_ = true;
        return AllocStatus::kOk;
    }

    void reset() {
        initialized_         = false;
        windowBase_          = 0ull;
        windowLimit_         = 0ull;
        windowBytes_         = 0ull;
        usedBytes_           = 0ull;
        freeBytes_           = 0ull;
        peakUsedBytes_       = 0ull;
        freeExtentCount_     = 0u;
        freeSlotTop_         = 0u;
        liveAllocations_     = 0u;
        peakLiveAllocations_ = 0u;
        totalAllocs_         = 0ull;
        totalFrees_          = 0ull;
        oomRejects_          = 0ull;
        doubleFreeRejects_   = 0ull;
        invalidFreeRejects_  = 0ull;
        for (uint32_t i = 0u; i < MaxAllocs; ++i) {
            slots_[i]         = ActiveSlot {};
            freeSlotStack_[i] = 0u;
        }
        for (uint32_t i = 0u; i < MaxExtents; ++i) {
            freeExtents_[i] = Extent {};
        }
    }

    bool isInitialized() const { return initialized_; }

    AllocStatus alloc(uint64_t size, uint64_t alignment, LowVaAllocation &out) {
        out = LowVaAllocation {};
        if (!initialized_) return AllocStatus::kNotInitialized;
        if (size == 0ull || (alignment != 0ull && !detail::is_pow2_u64(alignment))) {
            return AllocStatus::kInvalidArg;
        }

        uint64_t alignedSize = 0ull;
        if (!detail::align_up_u64(size, kLowVaPageSize, alignedSize)) {
            return AllocStatus::kTooLarge;
        }
        const uint64_t effAlign = alignment < kLowVaPageSize ? kLowVaPageSize : alignment;
        if (alignedSize > windowBytes_) {
            ++oomRejects_;
            return AllocStatus::kOutOfMemory;
        }
        if (freeSlotTop_ == 0u) {
            ++oomRejects_;
            return AllocStatus::kOutOfMemory;
        }

        uint32_t bestIdx   = MaxExtents;
        uint64_t bestVa    = 0ull;
        uint64_t bestWaste = ~0ull;

        for (uint32_t i = 0u; i < freeExtentCount_; ++i) {
            const Extent &e = freeExtents_[i];
            if (e.size < alignedSize) continue;
            uint64_t candidate = 0ull;
            if (!detail::align_up_u64(e.base, effAlign, candidate)) continue;
            const uint64_t extEnd = e.base + e.size;
            if (candidate < e.base || candidate > extEnd || alignedSize > (extEnd - candidate)) {
                continue;
            }
            const bool hasPrefix = (candidate > e.base);
            const bool hasSuffix = (candidate + alignedSize < extEnd);
            if (hasPrefix && hasSuffix && freeExtentCount_ >= MaxExtents) {
                continue;
            }
            const uint64_t waste = e.size - alignedSize;
            if (bestIdx == MaxExtents || waste < bestWaste) {
                bestIdx   = i;
                bestVa    = candidate;
                bestWaste = waste;
                if (waste == 0ull) break;
            }
        }

        if (bestIdx == MaxExtents) {
            ++oomRejects_;
            return AllocStatus::kOutOfMemory;
        }

        carveExtent(bestIdx, bestVa, alignedSize);
        commitSlot(bestVa, alignedSize, size, out);
        return AllocStatus::kOk;
    }

    // Reserve a specific page-aligned range inside the <4 GiB window (for fixed
    // address imports such as newBufferWithBytesNoCopy on 32-bit guest pages).
    AllocStatus reserveFixed(uint64_t fixedVa, uint64_t size, LowVaAllocation &out) {
        out = LowVaAllocation {};
        if (!initialized_) return AllocStatus::kNotInitialized;
        if (size == 0ull || (fixedVa & (kLowVaPageSize - 1ull)) != 0ull) {
            return AllocStatus::kInvalidArg;
        }
        uint64_t alignedSize = 0ull;
        if (!detail::align_up_u64(size, kLowVaPageSize, alignedSize)) {
            return AllocStatus::kTooLarge;
        }
        if (fixedVa < windowBase_ || fixedVa >= windowLimit_ ||
            alignedSize > (windowLimit_ - fixedVa)) {
            return AllocStatus::kInvalidArg;
        }
        if (freeSlotTop_ == 0u) {
            ++oomRejects_;
            return AllocStatus::kOutOfMemory;
        }

        const uint64_t reqEnd = fixedVa + alignedSize;
        for (uint32_t i = 0u; i < freeExtentCount_; ++i) {
            const Extent &e = freeExtents_[i];
            const uint64_t extEnd = e.base + e.size;
            if (fixedVa >= e.base && reqEnd <= extEnd) {
                const bool hasPrefix = (fixedVa > e.base);
                const bool hasSuffix = (reqEnd < extEnd);
                if (hasPrefix && hasSuffix && freeExtentCount_ >= MaxExtents) {
                    ++oomRejects_;
                    return AllocStatus::kOutOfMemory;
                }
                carveExtent(i, fixedVa, alignedSize);
                commitSlot(fixedVa, alignedSize, size, out);
                return AllocStatus::kOk;
            }
            if (e.base > fixedVa) break;
        }
        return AllocStatus::kOverlap;
    }

    AllocStatus free(const LowVaAllocation &a) {
        if (!initialized_) return AllocStatus::kNotInitialized;
        if (!a.valid || a.slot >= MaxAllocs || a.generation == 0u || a.size == 0ull ||
            (a.va & (kLowVaPageSize - 1ull)) != 0ull ||
            (a.size & (kLowVaPageSize - 1ull)) != 0ull ||
            a.va < windowBase_ || a.va >= windowLimit_ || a.size > (windowLimit_ - a.va)) {
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }

        ActiveSlot &s = slots_[a.slot];
        if (!s.active || s.generation != a.generation) {
            if (a.generation <= s.generation) {
                ++doubleFreeRejects_;
                return AllocStatus::kDoubleFree;
            }
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }
        if (s.base != a.va || s.size != a.size) {
            ++invalidFreeRejects_;
            return AllocStatus::kInvalidHandle;
        }

        s.active = false;
        freeSlotStack_[freeSlotTop_++] = a.slot;
        insertCoalesced(a.va, a.size);

        usedBytes_ -= a.size;
        freeBytes_ += a.size;
        --liveAllocations_;
        ++totalFrees_;
        return AllocStatus::kOk;
    }

    LowVaTelemetry telemetry() const {
        LowVaTelemetry t {};
        t.windowBase          = windowBase_;
        t.windowLimit         = windowLimit_;
        t.windowBytes         = windowBytes_;
        t.usedBytes           = usedBytes_;
        t.freeBytes           = freeBytes_;
        t.peakUsedBytes       = peakUsedBytes_;
        t.freeExtentCount     = freeExtentCount_;
        t.liveAllocations     = liveAllocations_;
        t.peakLiveAllocations = peakLiveAllocations_;
        t.totalAllocs         = totalAllocs_;
        t.totalFrees          = totalFrees_;
        t.oomRejects          = oomRejects_;
        t.doubleFreeRejects   = doubleFreeRejects_;
        t.invalidFreeRejects  = invalidFreeRejects_;

        uint64_t largest = 0ull;
        for (uint32_t i = 0u; i < freeExtentCount_; ++i) {
            if (freeExtents_[i].size > largest) largest = freeExtents_[i].size;
        }
        t.largestFreeExtent = largest;
        if (freeBytes_ > 0ull && freeBytes_ >= largest) {
            t.fragmentationBps = detail::ratio_bps_u64(freeBytes_ - largest, freeBytes_);
        }
        return t;
    }

private:
    void carveExtent(uint32_t idx, uint64_t va, uint64_t size) {
        const Extent orig   = freeExtents_[idx];
        const uint64_t end  = va + size;
        const uint64_t oEnd = orig.base + orig.size;
        const bool hasLeft  = (va > orig.base);
        const bool hasRight = (end < oEnd);

        if (!hasLeft && !hasRight) {
            for (uint32_t i = idx; i + 1u < freeExtentCount_; ++i) {
                freeExtents_[i] = freeExtents_[i + 1u];
            }
            --freeExtentCount_;
        } else if (hasLeft && !hasRight) {
            freeExtents_[idx].size = va - orig.base;
        } else if (!hasLeft && hasRight) {
            freeExtents_[idx].base = end;
            freeExtents_[idx].size = oEnd - end;
        } else {
            for (uint32_t i = freeExtentCount_; i > idx + 1u; --i) {
                freeExtents_[i] = freeExtents_[i - 1u];
            }
            freeExtents_[idx].size     = va - orig.base;
            freeExtents_[idx + 1u]     = Extent { end, oEnd - end };
            ++freeExtentCount_;
        }
    }

    void commitSlot(uint64_t va, uint64_t alignedSize, uint64_t requestedSize,
                    LowVaAllocation &out) {
        const uint32_t slotIdx = freeSlotStack_[--freeSlotTop_];
        ActiveSlot &s = slots_[slotIdx];
        s.generation     = (s.generation == 0xFFFFFFFFu) ? 1u : (s.generation + 1u);
        s.base           = va;
        s.size           = alignedSize;
        s.requestedBytes = requestedSize;
        s.active         = true;

        usedBytes_ += alignedSize;
        freeBytes_ -= alignedSize;
        if (usedBytes_ > peakUsedBytes_) peakUsedBytes_ = usedBytes_;
        ++liveAllocations_;
        if (liveAllocations_ > peakLiveAllocations_) peakLiveAllocations_ = liveAllocations_;
        ++totalAllocs_;

        out.va             = va;
        out.requestedBytes = requestedSize;
        out.size           = alignedSize;
        out.slot           = slotIdx;
        out.generation     = s.generation;
        out.valid          = 1u;
    }

    void insertCoalesced(uint64_t base, uint64_t size) {
        // Binary search for first free extent with e.base >= base.
        uint32_t lo = 0u;
        uint32_t hi = freeExtentCount_;
        while (lo < hi) {
            const uint32_t mid = lo + ((hi - lo) >> 1);
            if (freeExtents_[mid].base < base) lo = mid + 1u;
            else                               hi = mid;
        }
        const uint32_t pos = lo;
        const bool mergeLeft =
            (pos > 0u) && (freeExtents_[pos - 1u].base + freeExtents_[pos - 1u].size == base);
        const bool mergeRight =
            (pos < freeExtentCount_) && (base + size == freeExtents_[pos].base);

        if (mergeLeft && mergeRight) {
            freeExtents_[pos - 1u].size += size + freeExtents_[pos].size;
            for (uint32_t i = pos; i + 1u < freeExtentCount_; ++i) {
                freeExtents_[i] = freeExtents_[i + 1u];
            }
            --freeExtentCount_;
        } else if (mergeLeft) {
            freeExtents_[pos - 1u].size += size;
        } else if (mergeRight) {
            freeExtents_[pos].base = base;
            freeExtents_[pos].size += size;
        } else {
            for (uint32_t i = freeExtentCount_; i > pos; --i) {
                freeExtents_[i] = freeExtents_[i - 1u];
            }
            freeExtents_[pos] = Extent { base, size };
            ++freeExtentCount_;
        }
    }

    bool       initialized_         { false };
    uint64_t   windowBase_          { 0ull };
    uint64_t   windowLimit_         { 0ull };
    uint64_t   windowBytes_         { 0ull };
    uint64_t   usedBytes_           { 0ull };
    uint64_t   freeBytes_           { 0ull };
    uint64_t   peakUsedBytes_       { 0ull };
    uint32_t   freeExtentCount_     { 0u };
    uint32_t   freeSlotTop_         { 0u };
    uint32_t   liveAllocations_     { 0u };
    uint32_t   peakLiveAllocations_ { 0u };
    uint64_t   totalAllocs_         { 0ull };
    uint64_t   totalFrees_          { 0ull };
    uint64_t   oomRejects_          { 0ull };
    uint64_t   doubleFreeRejects_   { 0ull };
    uint64_t   invalidFreeRejects_  { 0ull };
    uint32_t   freeSlotStack_[MaxAllocs] {};
    ActiveSlot slots_[MaxAllocs] {};
    Extent     freeExtents_[MaxExtents] {};
};

using LowVaAllocator = LowVaAllocatorT<1024u>;

} // namespace garnet::v030
