// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure state machine and policy decisions for IOAccelResource2 / GarnetVidMemory
// VRAM backing, Full-BAR vs Small-BAR placement, lock-order invariants, SDMA
// pageon/pageoff skipping, and refcounted GarnetSharedVramBo lifecycle.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "garnet_boot_default_pure.h"
#include "garnet_ioaccel_offsets_pure.h"

namespace garnet_ioaccel {

constexpr uint32_t kLinearPitchAlign       = 256u;
constexpr uint64_t kVramPageSize           = 4096ull;
constexpr uint64_t kMaxIoAccelBoBytes      = 512ull << 20;
constexpr uint64_t kVisHeadroomBytes       = 64ull << 20; // Preserve visible headroom on Full-BAR before spilling to hi.
constexpr uint64_t kProducerWaitTimeoutNs  = 2000000000ull; // 2000 ms bounded wait on producer timeline.
constexpr uint32_t kPagingStageChunkBytes  = 16u * 1024u * 1024u;
constexpr uint32_t kMaxSurfaceDim          = 16384u;

// Default-ON unless garnet-ioaccel-res=0 is passed on boot-args.
constexpr bool ioaccel_res_boot_enabled(bool argPresent, uint32_t argVal) {
    return garnetboot::on_unless_zero(argPresent, argVal);
}

// Passive probing runs while boot-arg enabled, GPU not hung, and prober not failed.
constexpr bool ioaccel_res_can_probe(bool bootOn, bool gpuHung, ProbeState probeState) {
    return bootOn && !gpuHung && probeState != ProbeState::kFailed;
}

// Advertise RDNA4N_CAP_IOACCEL_RES during kUnprobed/kProbing/kValid (withheld when
// garnet-ioaccel-res=0, GPU hung, or kFailed) so early daemons like WindowServer
// that cache GET_INFO once at device init still enter ioaccel_vram once kValid latches.
constexpr bool ioaccel_res_cap_advertised(bool bootOn, bool gpuHung, ProbeState probeState) {
    return ioaccel_res_can_probe(bootOn, gpuHung, probeState);
}

// Fail-closed activation: VRAM takeover activates ONLY after GarnetOffsetProber
// proves all core pointer offsets and reaches kValid (never in kUnprobed/kProbing).
constexpr bool ioaccel_res_active(bool bootOn, bool gpuHung, ProbeState probeState) {
    return bootOn && !gpuHung && probeState == ProbeState::kValid;
}

// Gate legacy res62_flow kResShortcutBit behind !ioaccelResActive.
constexpr bool res62_should_shortcut(bool legacyShortcutSwitch, bool ioaccelResActive) {
    return legacyShortcutSwitch && !ioaccelResActive;
}

// Resolve IOAccelMemory::getLength() call target: accept direct family vtable pointers
// (raw IOAccelSysMemory/IOAccelVidMemory or BootKC late-bind) and verified subclasses
// (GarnetSysMemory/GarnetVidMemory AuxKC forwarder thunks) by falling back to the
// validated IOAcceleratorFamily2 base getter when OSMetaClass ancestry matches.
enum class MemLenTarget : uint8_t {
    kReject         = 0u,
    kCallSlotFn     = 1u,
    kCallSysMemBase = 2u,
    kCallVidMemBase = 3u,
};

constexpr MemLenTarget select_mem_get_length_target(uint64_t fnAddr, uint64_t sysFn,
                                                    uint64_t vidFn, bool isSysMeta,
                                                    bool isVidMeta) {
    if (fnAddr == 0ull) return MemLenTarget::kReject;
    if ((sysFn != 0ull && fnAddr == sysFn) || (vidFn != 0ull && fnAddr == vidFn)) {
        return MemLenTarget::kCallSlotFn;
    }
    if (isSysMeta && sysFn != 0ull) return MemLenTarget::kCallSysMemBase;
    if (isVidMeta && vidFn != 0ull) return MemLenTarget::kCallVidMemBase;
    return MemLenTarget::kReject;
}

constexpr uint32_t align_up_256(uint32_t v) {
    return (v == 0u || v > (0xFFFFFFFFu - (kLinearPitchAlign - 1u)))
               ? 0u
               : ((v + (kLinearPitchAlign - 1u)) & ~(kLinearPitchAlign - 1u));
}

constexpr uint64_t align_up_page(uint64_t v) {
    return (v == 0ull || v > (0xFFFFFFFFFFFFFFFFull - (kVramPageSize - 1ull)))
               ? 0ull
               : ((v + (kVramPageSize - 1ull)) & ~(kVramPageSize - 1ull));
}

struct LinearLayout {
    bool     ok        { false };
    uint32_t vramPitch { 0u };
    uint64_t allocSize { 0ull };
};

constexpr LinearLayout compute_linear_layout(uint32_t width, uint32_t height,
                                             uint32_t surfBpr, uint32_t bpp,
                                             uint64_t sysMemLen) {
    if (width == 0u || height == 0u || width > kMaxSurfaceDim || height > kMaxSurfaceDim) {
        return LinearLayout {};
    }
    const uint64_t minFromBpp = static_cast<uint64_t>(width) * static_cast<uint64_t>(bpp);
    uint64_t rowBytes = static_cast<uint64_t>(surfBpr);
    if (minFromBpp > rowBytes) rowBytes = minFromBpp;
    if (rowBytes == 0ull || rowBytes > 0x10000000ull) {
        return LinearLayout {};
    }
    const uint32_t pitch = align_up_256(static_cast<uint32_t>(rowBytes));
    if (pitch == 0u) return LinearLayout {};

    uint64_t rawBytes = static_cast<uint64_t>(pitch) * static_cast<uint64_t>(height);
    if (sysMemLen > rawBytes && sysMemLen <= kMaxIoAccelBoBytes) {
        rawBytes = sysMemLen;
    }
    const uint64_t allocBytes = align_up_page(rawBytes);
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes) {
        return LinearLayout {};
    }
    return LinearLayout{ true, pitch, allocBytes };
}

// ---- Full-BAR vs Small-BAR placement policy --------------------------------
enum class VramPoolChoice : uint8_t {
    kNone    = 0u,
    kVisible = 1u,
    kHigh    = 2u,
};

constexpr VramPoolChoice choose_vram_pool(bool fullBar, bool isScanout,
                                          uint64_t visFree, uint64_t hiFree,
                                          uint64_t allocBytes,
                                          uint64_t visHeadroom = kVisHeadroomBytes) {
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes) {
        return VramPoolChoice::kNone;
    }
    if (isScanout) {
        return (visFree >= allocBytes) ? VramPoolChoice::kVisible : VramPoolChoice::kNone;
    }
    if (!fullBar) {
        // Small-BAR (256 MiB BAR0): protect visible pool for DCN scanout and kernel IBs.
        return (hiFree >= allocBytes) ? VramPoolChoice::kHigh : VramPoolChoice::kNone;
    }
    // Full-BAR: prefer visible pool while headroom remains, spill to hi pool if tight.
    if (visFree >= allocBytes && (visFree - allocBytes) >= visHeadroom) {
        return VramPoolChoice::kVisible;
    }
    if (hiFree >= allocBytes) {
        return VramPoolChoice::kHigh;
    }
    if (visFree >= allocBytes) {
        return VramPoolChoice::kVisible;
    }
    return VramPoolChoice::kNone;
}

// Secondary pool retry when the primary pool is fragmented despite sufficient aggregate bytes.
constexpr VramPoolChoice fallback_vram_pool(VramPoolChoice primary, bool fullBar, bool isScanout,
                                            uint64_t visFree, uint64_t hiFree,
                                            uint64_t allocBytes) {
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes || isScanout) {
        return VramPoolChoice::kNone;
    }
    if (primary == VramPoolChoice::kVisible && hiFree >= allocBytes) {
        return VramPoolChoice::kHigh;
    }
    if (primary == VramPoolChoice::kHigh && fullBar && visFree >= allocBytes) {
        return VramPoolChoice::kVisible;
    }
    return VramPoolChoice::kNone;
}

// Non-scanout visible VRAM BOs use full 48-bit GPU MC / BAR0 offsets (including >4 GiB on 16/24/32 GiB
// Full-BAR GPUs) and only require 256B alignment, visible-span bounds, and console non-overlap.
constexpr bool visible_vram_range_ok(uint64_t mc, uint64_t size,
                                     uint64_t vramStart, uint64_t visibleVramSize,
                                     uint64_t consoleMc, uint64_t consoleSize) {
    if (size == 0ull || (mc & (kLinearPitchAlign - 1ull)) != 0ull) return false;
    if (vramStart == 0ull || visibleVramSize == 0ull) return false;
    if (mc < vramStart || mc > 0xFFFFFFFFFFFFFFFFull - size) return false;
    const uint64_t off = mc - vramStart;
    if (off > visibleVramSize || size > visibleVramSize - off) return false;
    const uint64_t end = mc + size;
    if (consoleSize != 0ull && consoleMc <= 0xFFFFFFFFFFFFFFFFull - consoleSize) {
        const uint64_t consoleEnd = consoleMc + consoleSize;
        if (mc < consoleEnd && end > consoleMc) return false;
    }
    return true;
}

constexpr bool visible_console_hi_ok(uint64_t mc, uint64_t size,
                                     uint64_t consoleMc, uint64_t consoleSize,
                                     uint32_t consoleHi) {
    if (size == 0ull || (mc & (kLinearPitchAlign - 1ull)) != 0ull) return false;
    if (mc > 0xFFFFFFFFFFFFFFFFull - size) return false;
    const uint64_t end = mc + size;
    if (static_cast<uint32_t>(mc >> 32) != consoleHi) return false;
    if (static_cast<uint32_t>((end - 1ull) >> 32) != consoleHi) return false;
    if (consoleSize != 0ull && consoleMc <= 0xFFFFFFFFFFFFFFFFull - consoleSize) {
        const uint64_t consoleEnd = consoleMc + consoleSize;
        if (mc < consoleEnd && end > consoleMc) return false;
    }
    return true;
}

// Compute BAR0 physical segment for GarnetVidMemory::getPhysicalSegment (slot 43).
// Non-visible (Small-BAR hi-pool) BOs fail closed with phys=0, len=0.
inline bool compute_physical_segment(bool boVis, uint64_t offset, uint64_t boSize,
                                     uint64_t vramStart, uint64_t bar0Phys, uint64_t bar0Size,
                                     uint64_t gpuMc, uint64_t *physOut, uint64_t *lenOut) {
    if (physOut) *physOut = 0ull;
    if (lenOut) *lenOut = 0ull;
    if (!boVis || boSize == 0ull || offset >= boSize || gpuMc < vramStart) return false;
    const uint64_t vramOff = gpuMc - vramStart;
    if (vramOff > bar0Size || boSize > bar0Size - vramOff) return false;
    const uint64_t segOff = vramOff + offset;
    if (bar0Phys > 0xFFFFFFFFFFFFFFFFull - segOff) return false;
    if (physOut) *physOut = bar0Phys + segOff;
    if (lenOut) *lenOut = boSize - offset;
    return true;
}

// CPU span for the Full-BAR fallback copy; bar0Va is DeviceContext::bar0.
inline bool bar0_fallback_span(uintptr_t bar0Va, uint64_t bar0CpuBound, uint64_t vramStart,
                               uint64_t vramMc, uint64_t bytes, uintptr_t *cpuOut) {
    if (cpuOut) *cpuOut = 0u;
    if (!cpuOut || bar0Va == 0u || bar0CpuBound == 0ull || vramStart == 0ull || bytes == 0ull) {
        return false;
    }
    if (vramMc < vramStart || vramMc > 0xFFFFFFFFFFFFFFFFull - bytes) {
        return false;
    }
    const uint64_t off = vramMc - vramStart;
    if (off > bar0CpuBound || bytes > bar0CpuBound - off) {
        return false;
    }
    const uintptr_t maxPtr = ~static_cast<uintptr_t>(0);
    if (off > static_cast<uint64_t>(maxPtr) || bytes > static_cast<uint64_t>(maxPtr)) {
        return false;
    }
    const uintptr_t offPtr = static_cast<uintptr_t>(off);
    const uintptr_t bytesPtr = static_cast<uintptr_t>(bytes);
    if (bar0Va > maxPtr - offPtr) return false;
    const uintptr_t startVa = bar0Va + offPtr;
    if (startVa > maxPtr - bytesPtr) return false;
    *cpuOut = startVa;
    return true;
}

// ---- Paging (pageon / pageoff) & row-stride transfer planning --------------
enum class PagingAction : uint8_t {
    kSkipNoOp     = 0u,
    kSdmaTransfer = 1u,
    kBar0Fallback = 2u,
    kFailClosed   = 3u,
};

constexpr PagingAction decide_pageoff(bool gpuDirty, bool sdmaReady, bool gpuHung, bool boVis) {
    if (!gpuDirty) return PagingAction::kSkipNoOp;
    if (sdmaReady && !gpuHung) return PagingAction::kSdmaTransfer;
    if (boVis) return PagingAction::kBar0Fallback;
    return PagingAction::kFailClosed;
}

constexpr PagingAction decide_pageon(uint32_t curSeed, uint32_t lastSyncedSeed, bool vramValid,
                                     bool sdmaReady, bool gpuHung, bool boVis) {
    if (vramValid && curSeed == lastSyncedSeed) return PagingAction::kSkipNoOp;
    if (sdmaReady && !gpuHung) return PagingAction::kSdmaTransfer;
    if (boVis) return PagingAction::kBar0Fallback;
    return PagingAction::kFailClosed;
}

struct TransferPlan {
    bool     ok         { false };
    bool     bulkLinear { false };
    uint32_t rowBytes   { 0u };
    uint32_t vramPitch  { 0u };
    uint32_t surfBpr    { 0u };
    uint32_t rows       { 0u };
    uint64_t totalBytes { 0ull };
};

constexpr TransferPlan plan_paging_transfer(uint32_t vramPitch, uint32_t surfBpr,
                                            uint32_t height, uint64_t boSize, uint64_t mdLen) {
    if (boSize == 0ull || mdLen == 0ull) return TransferPlan {};
    if (height == 0u || surfBpr == 0u || vramPitch == 0u || vramPitch == surfBpr) {
        const uint64_t bytes = (boSize < mdLen) ? boSize : mdLen;
        return TransferPlan{ bytes != 0ull, true, 0u, vramPitch, surfBpr, height, bytes };
    }
    const uint32_t rowBytes = (vramPitch < surfBpr) ? vramPitch : surfBpr;
    const uint64_t vramNeed = static_cast<uint64_t>(vramPitch) * static_cast<uint64_t>(height);
    const uint64_t mdNeed   = static_cast<uint64_t>(surfBpr) * static_cast<uint64_t>(height);
    if (vramNeed > boSize || mdNeed > mdLen) return TransferPlan {};
    return TransferPlan{ true, false, rowBytes, vramPitch, surfBpr, height,
                         static_cast<uint64_t>(rowBytes) * static_cast<uint64_t>(height) };
}

// ---- Lock-order invariant verifier -----------------------------------------
enum class LockId : uint8_t {
    kIOSurfaceLock    = 0u, // External: IOSurface+0x50
    kAccelCacheGate   = 1u, // External: IOGraphicsAccelerator2::deviceCacheControl
    kResRegLock       = 2u, // Leaf metadata lock: MUST be dropped before wire/SDMA/Ranks 0..4
    kGfxOffGuard      = 3u, // Rank 0
    kSessionLock      = 4u, // Rank 1
    kVramPoolLock     = 5u, // Rank 2a
    kVmidLock         = 6u, // Rank 2b
    kSdmaLock         = 7u, // Rank 3
    kTlbLock          = 8u, // Rank 4
    kCount            = 9u,
};

constexpr uint32_t lock_bit(LockId id) {
    return 1u << static_cast<uint32_t>(id);
}

struct LockOrderChecker {
    uint32_t heldMask { 0u };
    bool     violated { false };

    static constexpr uint32_t bit(LockId id) {
        return lock_bit(id);
    }

    static constexpr uint32_t kRanks0To4Mask =
        lock_bit(LockId::kGfxOffGuard) | lock_bit(LockId::kSessionLock) |
        lock_bit(LockId::kVramPoolLock) | lock_bit(LockId::kVmidLock) |
        lock_bit(LockId::kSdmaLock) | lock_bit(LockId::kTlbLock);

    bool acquire(LockId id) {
        const uint32_t b = bit(id);
        if ((heldMask & b) != 0u) {
            violated = true;
            return false;
        }
        // Never acquire external IOSurface / DisplayPipe gates under Ranks 0..4 or gResRegLock.
        if ((id == LockId::kIOSurfaceLock || id == LockId::kAccelCacheGate) &&
            (heldMask & (kRanks0To4Mask | bit(LockId::kResRegLock))) != 0u) {
            violated = true;
            return false;
        }
        // gResRegLock is strictly a leaf: nothing else may be acquired while holding it.
        if ((heldMask & bit(LockId::kResRegLock)) != 0u) {
            violated = true;
            return false;
        }
        // Strict ascending rank order within Ranks 0..4.
        if ((b & kRanks0To4Mask) != 0u) {
            const uint32_t higherMask = ~((b << 1) - 1u) & kRanks0To4Mask;
            if ((heldMask & higherMask) != 0u) {
                violated = true;
                return false;
            }
        }
        heldMask |= b;
        return true;
    }

    bool release(LockId id) {
        const uint32_t b = bit(id);
        if ((heldMask & b) == 0u) {
            violated = true;
            return false;
        }
        heldMask &= ~b;
        return true;
    }

    // IOMemoryDescriptor::prepare/complete must never run under gResRegLock or Ranks 0..4.
    bool check_wire_md_allowed() {
        if ((heldMask & (kRanks0To4Mask | bit(LockId::kResRegLock))) != 0u) {
            violated = true;
            return false;
        }
        return true;
    }
};

// ---- Pure refcounted registry model (for host ASan/UBSan tests) ------------
struct PureSharedBo {
    bool     inUse          { false };
    uint32_t id             { 0u };
    uint32_t refcnt         { 0u };
    uint64_t gpu_mc         { 0ull };
    uint64_t size           { 0ull };
    uint32_t vram_pitch     { 0u };
    uint32_t width          { 0u };
    uint32_t height         { 0u };
    uint32_t surf_bpr       { 0u };
    uint32_t iosurface_id   { 0u };
    bool     vis            { false };
    bool     vram_valid     { false };
    bool     gpu_dirty      { false };
    uint32_t last_synced_seed { 0u };
    uint64_t write_gen      { 0ull };
    uint64_t fence_token    { 0ull };
    uint64_t fence_value    { 0ull };
};

struct PureResSlot {
    bool     inUse        { false };
    uint64_t resSelf      { 0ull };
    uint64_t vmSelf       { 0ull };
    uint64_t surfPtr      { 0ull };
    uint64_t ownerTask    { 0ull };
    uint32_t resourceId   { 0u };
    uint32_t iosurfaceId  { 0u };
    uint32_t prepareDepth { 0u };
    uint32_t boIdx        { 0xFFFFFFFFu };
};

struct PureVmSlot {
    bool     inUse  { false };
    uint64_t vmSelf { 0ull };
    uint32_t boIdx  { 0xFFFFFFFFu };
};

struct PureResRegistry {
    static constexpr uint32_t kCap = 32u;

    PureSharedBo bos[kCap] {};
    PureResSlot  res[kCap] {};
    PureVmSlot   vms[kCap] {};
    uint32_t     nextBoId      { 1u };
    uint32_t     deferredFrees { 0u };
    uint64_t     lastFreedMc   { 0ull };

    uint32_t alloc_vidmem(uint64_t vmSelf, uint64_t mc, uint64_t size, uint32_t pitch, bool vis) {
        if (vmSelf == 0ull || size == 0ull) return 0xFFFFFFFFu;
        uint32_t bi = 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (!bos[i].inUse) { bi = i; break; }
        }
        uint32_t vi = 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (vms[i].inUse && vms[i].vmSelf == vmSelf) return vms[i].boIdx;
            if (!vms[i].inUse && vi == 0xFFFFFFFFu) vi = i;
        }
        if (bi == 0xFFFFFFFFu || vi == 0xFFFFFFFFu) return 0xFFFFFFFFu;

        bos[bi] = PureSharedBo{};
        bos[bi].inUse = true;
        bos[bi].id = nextBoId++;
        bos[bi].refcnt = 1u; // Held by GarnetVidMemory
        bos[bi].gpu_mc = mc;
        bos[bi].size = size;
        bos[bi].vram_pitch = pitch;
        bos[bi].vis = vis;

        vms[vi] = PureVmSlot{ true, vmSelf, bi };
        return bi;
    }

    void retain_bo(uint32_t bi) {
        if (bi < kCap && bos[bi].inUse) {
            ++bos[bi].refcnt;
        }
    }

    void release_bo(uint32_t bi, bool gpuHung = false) {
        if (bi >= kCap || !bos[bi].inUse || bos[bi].refcnt == 0u) return;
        --bos[bi].refcnt;
        if (bos[bi].refcnt == 0u) {
            if (!gpuHung) {
                ++deferredFrees;
                lastFreedMc = bos[bi].gpu_mc;
            }
            bos[bi].inUse = false;
        }
    }

    void vidmem_dealloc_or_free(uint64_t vmSelf, bool gpuHung = false) {
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (vms[i].inUse && vms[i].vmSelf == vmSelf) {
                const uint32_t bi = vms[i].boIdx;
                vms[i].inUse = false;
                vms[i].vmSelf = 0ull;
                vms[i].boIdx = 0xFFFFFFFFu;
                release_bo(bi, gpuHung);
                return;
            }
        }
    }

    bool res_initialize(uint64_t resSelf, uint64_t vmSelf, uint64_t surfPtr,
                        uint64_t ownerTask, uint32_t resourceId, uint32_t iosurfId) {
        if (resSelf == 0ull || ownerTask == 0ull) return false;
        uint32_t bi = 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (vms[i].inUse && vms[i].vmSelf == vmSelf) { bi = vms[i].boIdx; break; }
        }
        if (bi == 0xFFFFFFFFu) return false;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (!res[i].inUse) {
                retain_bo(bi);
                res[i] = PureResSlot{ true, resSelf, vmSelf, surfPtr, ownerTask, resourceId, iosurfId, 0u, bi };
                if (iosurfId != 0u && bos[bi].iosurface_id == 0u) {
                    bos[bi].iosurface_id = iosurfId;
                }
                return true;
            }
        }
        return false;
    }

    void res_free(uint64_t resSelf, bool gpuHung = false) {
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (res[i].inUse && res[i].resSelf == resSelf) {
                const uint32_t bi = res[i].boIdx;
                res[i].inUse = false;
                release_bo(bi, gpuHung);
                return;
            }
        }
    }

    // Zero-trust ownership lookup: requires ownerTask == callerTask and matching iosurface/resource IDs.
    uint32_t import_for_task(uint64_t callerTask, uint32_t iosurfId, uint32_t resourceId) {
        if (callerTask == 0ull || iosurfId == 0u || resourceId == 0u) return 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (!res[i].inUse || res[i].ownerTask != callerTask) continue;
            if (res[i].resourceId != 0u && res[i].resourceId != resourceId) continue;
            if (res[i].iosurfaceId != 0u && res[i].iosurfaceId != iosurfId) continue;
            const uint32_t bi = res[i].boIdx;
            if (bi >= kCap || !bos[bi].inUse) continue;
            if (bos[bi].iosurface_id != 0u && bos[bi].iosurface_id != iosurfId) continue;
            res[i].resourceId = resourceId;
            res[i].iosurfaceId = iosurfId;
            bos[bi].iosurface_id = iosurfId;
            retain_bo(bi); // Session BO handle ref
            return bi;
        }
        return 0xFFFFFFFFu;
    }
};

} // namespace garnet_ioaccel
