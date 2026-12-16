// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure bridge helpers for wiring garnet::v030::VramSlabPoolT (4 KiB..64 MiB O(1)
// buckets) and garnet::v030::LowVaAllocatorT (<4 GiB coalescing window) into
// Garnet's kernel VRAM/VM allocator. Zero IOKit/framework includes so host
// ASan+UBSan tests exercise the exact kernel sizing, packing, and carve paths.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amdgpu_vram.h"
#include "../../v030/garnet_vram_slab_pure.h"

namespace amdgpu {
namespace vram_slab {

constexpr uint32_t kKernelSlabMaxChunks = 16u;
using KernelSlabPool = garnet::v030::VramSlabPoolT<kKernelSlabMaxChunks, garnet::v030::kSlabMaxShift>;

// Default ON; boot-arg garnet-vram-slab=0 disables the O(1) slab pool and
// <4 GiB low-VA tracker cleanly with direct fallback to VRAMBumpAllocator.
constexpr bool boot_enabled(bool present, uint32_t val) {
    return !present || val != 0u;
}

struct SlabArenaPlan {
    uint64_t chunkBytes { 0ull };
    uint32_t chunkCount { 0u };
    uint64_t arenaBytes { 0ull };
    bool     valid      { false };
};

// Plan a power-of-two slab arena carved from a VRAM range pool without starving
// Small-BAR visible BAR0 (console/cursor/PT/scanout) or large >64 MiB range BOs.
constexpr SlabArenaPlan plan_slab_arena(uint64_t poolSize, bool isSmallBarVis,
                                        uint32_t maxChunks = kKernelSlabMaxChunks) {
    SlabArenaPlan plan {};
    if (maxChunks == 0u) return plan;

    if (isSmallBarVis) {
        constexpr uint64_t kSmallChunk = 4ull << 20; // 4 MiB chunks (4 KiB..4 MiB buckets)
        if (poolSize < (32ull << 20)) return plan;
        uint64_t want = (poolSize / 8ull) / kSmallChunk;
        if (want < 2ull) want = 2ull;
        if (want > 4ull) want = 4ull;
        if (want > maxChunks) want = maxChunks;
        plan.chunkBytes = kSmallChunk;
        plan.chunkCount = static_cast<uint32_t>(want);
        plan.arenaBytes = kSmallChunk * want;
        plan.valid      = (plan.arenaBytes < poolSize);
        return plan;
    }

    uint64_t chunk = 0ull;
    if (poolSize >= (512ull << 20)) {
        chunk = garnet::v030::kSlabMaxBytes; // 64 MiB chunks => full 4 KiB..64 MiB buckets
    } else if (poolSize >= (128ull << 20)) {
        chunk = 16ull << 20;
    } else if (poolSize >= (32ull << 20)) {
        chunk = 4ull << 20;
    } else {
        return plan;
    }

    uint64_t want = (poolSize / 4ull) / chunk;
    if (want < 2ull && poolSize >= chunk * 4ull) want = 2ull;
    if (want == 0ull) return plan;
    if (want > maxChunks) want = maxChunks;
    plan.chunkBytes = chunk;
    plan.chunkCount = static_cast<uint32_t>(want);
    plan.arenaBytes = chunk * want;
    plan.valid      = (plan.arenaBytes < poolSize);
    return plan;
}

inline void pack_slab_into_vram(const garnet::v030::SlabAllocation &sa,
                                uint64_t poolBaseMc, uint8_t *poolCpuBase,
                                bool hi, uint64_t reqAlign, VRAMAllocation &out) {
    out = VRAMAllocation {};
    out.gpu_va          = sa.gpuVa;
    out.cpu_ptr         = (!hi && poolCpuBase != nullptr && sa.gpuVa >= poolBaseMc)
                              ? (poolCpuBase + (sa.gpuVa - poolBaseMc))
                              : nullptr;
    out.size            = sa.allocatedBytes;
    out.alignment       = (reqAlign > sa.allocatedBytes) ? reqAlign : sa.allocatedBytes;
    out.slab_requested  = static_cast<uint32_t>(sa.requestedBytes);
    out.slab_chunk_idx  = sa.chunkIdx;
    out.slab_slot_idx   = sa.slotIdx;
    out.slab_chunk_gen  = sa.chunkGeneration;
    out.slab_slot_gen   = sa.slotGeneration;
    out.slab_bucket_idx = sa.bucketIdx;
    out.slab_valid      = sa.valid;
    out.slab_hi         = hi ? 1u : 0u;
    out._slab_pad       = 0u;
}

inline bool unpack_vram_to_slab(const VRAMAllocation &a, garnet::v030::SlabAllocation &out) {
    out = garnet::v030::SlabAllocation {};
    if (a.slab_valid == 0u) return false;
    out.gpuVa           = a.gpu_va;
    out.requestedBytes  = static_cast<uint64_t>(a.slab_requested);
    out.allocatedBytes  = a.size;
    out.chunkIdx        = a.slab_chunk_idx;
    out.slotIdx         = a.slab_slot_idx;
    out.chunkGeneration = a.slab_chunk_gen;
    out.slotGeneration  = a.slab_slot_gen;
    out.bucketIdx       = a.slab_bucket_idx;
    out.valid           = a.slab_valid;
    return true;
}

constexpr uint64_t compute_slab_free_bytes(uint64_t arenaBytes, uint64_t allocatedBytesLive) {
    return (arenaBytes >= allocatedBytesLive) ? (arenaBytes - allocatedBytesLive) : 0ull;
}

// Per-session coalescing <4 GiB low-VA reservation tracker built on
// garnet::v030::LowVaAllocatorT. Must be heap-allocated (~84 KiB).
template <uint32_t MaxAllocs = 1024u>
class LowVaMapTrackerT {
public:
    garnet::v030::AllocStatus init(uint64_t base = garnet::v030::kLowVaWindowBase,
                                   uint64_t limit = garnet::v030::kLowVaWindowLimit) {
        clearRecords();
        return alloc_.init(base, limit);
    }

    void reset() {
        clearRecords();
        alloc_.reset();
    }

    bool isInitialized() const { return alloc_.isInitialized(); }

    garnet::v030::AllocStatus alloc(uint64_t size, uint64_t align,
                                    garnet::v030::LowVaAllocation &out) {
        const auto st = alloc_.alloc(size, align, out);
        if (st == garnet::v030::AllocStatus::kOk && out.slot < MaxAllocs) {
            records_[out.slot] = out;
        }
        return st;
    }

    garnet::v030::AllocStatus reserveFixed(uint64_t va, uint64_t size,
                                           garnet::v030::LowVaAllocation &out) {
        const auto st = alloc_.reserveFixed(va, size, out);
        if (st == garnet::v030::AllocStatus::kOk && out.slot < MaxAllocs) {
            records_[out.slot] = out;
        }
        return st;
    }

    garnet::v030::AllocStatus freeHandle(const garnet::v030::LowVaAllocation &a) {
        const auto st = alloc_.free(a);
        if (st == garnet::v030::AllocStatus::kOk && a.slot < MaxAllocs &&
            records_[a.slot].valid && records_[a.slot].generation == a.generation) {
            records_[a.slot] = garnet::v030::LowVaAllocation {};
        }
        return st;
    }

    // Release or carve any tracked low-VA reservations overlapping [va, va + size).
    // Preserves non-overlapping prefix/suffix extents when RDNA4N_VA_OP_CLEAR or
    // RDNA4N_VA_OP_REPLACE partially unmaps an existing mapping.
    uint32_t releaseRange(uint64_t va, uint64_t size) {
        if (!alloc_.isInitialized() || size == 0ull || va > (~0ull - size)) return 0u;
        const uint64_t cutStart = va;
        const uint64_t cutEnd   = va + size;
        if (cutEnd <= garnet::v030::kLowVaWindowBase ||
            cutStart >= garnet::v030::kLowVaWindowLimit) {
            return 0u;
        }

        uint32_t touched = 0u;
        for (uint32_t i = 0u; i < MaxAllocs; ++i) {
            if (!records_[i].valid) continue;
            const garnet::v030::LowVaAllocation cur = records_[i];
            const uint64_t rStart = cur.va;
            const uint64_t rEnd   = cur.va + cur.size;
            if (rEnd <= cutStart || rStart >= cutEnd) continue;

            if (alloc_.free(cur) != garnet::v030::AllocStatus::kOk) continue;
            records_[i] = garnet::v030::LowVaAllocation {};
            ++touched;

            if (rStart < cutStart) {
                garnet::v030::LowVaAllocation left {};
                if (alloc_.reserveFixed(rStart, cutStart - rStart, left) ==
                    garnet::v030::AllocStatus::kOk && left.slot < MaxAllocs) {
                    records_[left.slot] = left;
                }
            }
            if (rEnd > cutEnd) {
                garnet::v030::LowVaAllocation right {};
                if (alloc_.reserveFixed(cutEnd, rEnd - cutEnd, right) ==
                    garnet::v030::AllocStatus::kOk && right.slot < MaxAllocs) {
                    records_[right.slot] = right;
                }
            }
        }
        return touched;
    }

    garnet::v030::LowVaTelemetry telemetry() const { return alloc_.telemetry(); }

private:
    void clearRecords() {
        for (uint32_t i = 0u; i < MaxAllocs; ++i) {
            records_[i] = garnet::v030::LowVaAllocation {};
        }
    }

    garnet::v030::LowVaAllocatorT<MaxAllocs> alloc_ {};
    garnet::v030::LowVaAllocation            records_[MaxAllocs] {};
};

using KernelLowVaTracker = LowVaMapTrackerT<1024u>;

} // namespace vram_slab
} // namespace amdgpu
