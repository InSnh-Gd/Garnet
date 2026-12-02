// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions ported from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_gart.cpp,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)
// Uses batched write-combining PTE stores (WBAR0_64_WC) followed by a single
// storeFence() and HDP/TLB invalidation.

#include "amdgpu_gart.h"
#include "amdgpu_gmc.h"
#include "amdgpu_log.h"

#define GART_LOG(fmt, ...) AMDGPU_LOG("gart", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

constexpr uint64_t kGartDmaLimit = (1ull << 44);
constexpr uint64_t kGpuPageBytes = 4096ull;

inline bool gart_bus_valid(uint64_t addr, uint64_t bytes) {
    return bytes != 0ull && (addr & 4095ull) == 0ull && (bytes & 4095ull) == 0ull &&
           addr < kGartDmaLimit && bytes <= kGartDmaLimit - addr;
}

inline bool gart_pt_span_fits(const DeviceContext &dev, const GARTContext &gart,
                              uint64_t offset, uint64_t bytes) {
    if (!gart.enabled || !gart.gmc || bytes == 0ull) return false;
    if ((offset & 4095ull) != 0ull || (bytes & 4095ull) != 0ull) return false;
    if (offset > gart.gartSize || bytes > gart.gartSize - offset) return false;
    const uint64_t startPte = offset / kGpuPageBytes;
    const uint64_t countPte = bytes / kGpuPageBytes;
    if (startPte > gart.pageTableSize / 8ull ||
        countPte > (gart.pageTableSize / 8ull) - startPte) {
        return false;
    }
    const uint64_t barBound = bar0_cpu_bound(dev);
    return gart.pageTableVRAMOffset <= barBound &&
           gart.pageTableSize <= barBound - gart.pageTableVRAMOffset;
}

kern_return_t gart_flush_tlbs(DeviceContext &dev, const GARTContext &gart) {
    if (!gart.gmc) return kIOReturnNotReady;
    storeFence();
    amdgpu_hdp_flush(dev);
    if (gart.gmc->mmhub.gart_enabled) {
        const kern_return_t r = gmc_flush_gpu_tlb(dev, *gart.gmc, gart.gmc->mmhub, 0, 0);
        if (r != kIOReturnSuccess) return r;
    }
    if (gart.gmc->gfxhub.gart_enabled) {
        const kern_return_t r = gmc_flush_gpu_tlb(dev, *gart.gmc, gart.gmc->gfxhub, 0, 0);
        if (r != kIOReturnSuccess) return r;
    }
    return kIOReturnSuccess;
}

kern_return_t gart_bind_internal(DeviceContext &dev, GARTContext &gart,
                                 uint64_t busAddr, uint64_t sizeBytes,
                                 uint64_t alignment, GARTBinding *binding) {
    if (!binding || !gart.enabled || !gart.gmc) return kIOReturnNotReady;
    if (!gart_bus_valid(busAddr, sizeBytes)) return kIOReturnBadArgument;
    if (alignment < kGpuPageBytes || (alignment & (alignment - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }

    uint64_t cursor = gart.gmc->gart_bump_offset;
    if (cursor < gart.nextOffset) cursor = gart.nextOffset;
    const uint64_t alignedOff = (cursor + alignment - 1ull) & ~(alignment - 1ull);
    if (alignedOff < cursor || !gart_pt_span_fits(dev, gart, alignedOff, sizeBytes)) {
        return kIOReturnNoSpace;
    }

    const uint32_t pages = static_cast<uint32_t>(sizeBytes / kGpuPageBytes);
    const uint64_t basePte = alignedOff / kGpuPageBytes;
    for (uint32_t i = 0; i < pages; ++i) {
        const uint64_t pte = (busAddr + static_cast<uint64_t>(i) * kGpuPageBytes) |
                             PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(dev, gart.pageTableVRAMOffset + (basePte + i) * 8ull, pte);
    }

    const kern_return_t flushKr = gart_flush_tlbs(dev, gart);
    if (flushKr != kIOReturnSuccess) {
        return flushKr;
    }

    gart.nextOffset = alignedOff + sizeBytes;
    if (gart.gmc->gart_bump_offset < gart.nextOffset) {
        gart.gmc->gart_bump_offset = gart.nextOffset;
    }

    binding->busAddr = busAddr;
    binding->sizeBytes = sizeBytes;
    binding->gartOffset = alignedOff;
    binding->gartMCAddr = gart.gartStart + alignedOff;
    binding->numGPUPages = pages;
    binding->ready = true;
    return kIOReturnSuccess;
}

} // namespace

kern_return_t gart_init(DeviceContext &dev, GMCContext &gmc, GARTContext &gart) {
    gart = GARTContext {};
    if (!gmc.inited || gmc.gart_size == 0ull || (gmc.gart_size & 4095ull) != 0ull ||
        (gmc.gart_start & 4095ull) != 0ull || gmc.gart_pt_bus < gmc.vram_start) {
        return kIOReturnNotReady;
    }

    const uint64_t ptVramOff = gmc.gart_pt_bus - gmc.vram_start;
    const uint64_t pages = gmc.gart_size / kGpuPageBytes;
    if (pages > UINT32_MAX || pages > gmc.gart_pt_size / 8ull) {
        return kIOReturnNotReady;
    }
    const uint64_t barBound = bar0_cpu_bound(dev);
    if (ptVramOff > barBound || gmc.gart_pt_size > barBound - ptVramOff) {
        return kIOReturnNotReady;
    }

    gart.enabled = true;
    gart.pageTableVRAMOffset = ptVramOff;
    gart.pageTableSize = gmc.gart_pt_size;
    gart.numPTEs = static_cast<uint32_t>(pages);
    gart.gartStart = gmc.gart_start;
    gart.gartEnd = gmc.gart_start + gmc.gart_size - 1ull;
    gart.gartSize = gmc.gart_size;
    gart.nextOffset = gmc.gart_bump_offset;
    gart.gmc = &gmc;
    gart.reads_supported = true;

    GART_LOG("ready: [%#llx..%#llx) %u PTEs pt_off=%#llx",
             static_cast<unsigned long long>(gart.gartStart),
             static_cast<unsigned long long>(gart.gartEnd + 1ull),
             gart.numPTEs,
             static_cast<unsigned long long>(gart.pageTableVRAMOffset));
    return kIOReturnSuccess;
}

kern_return_t gart_bind_existing(DeviceContext &dev, GARTContext &gart,
                                 uint64_t busAddr, uint64_t sizeBytes,
                                 GARTBinding *binding) {
    if (!binding) return kIOReturnBadArgument;
    binding->ownsSysMem = false;
    return gart_bind_internal(dev, gart, busAddr, sizeBytes, kGpuPageBytes, binding);
}

kern_return_t gart_bind_sysmem(DeviceContext &dev, GARTContext &gart,
                               uint64_t sizeBytes, uint64_t alignment,
                               GARTBinding *outBinding) {
    if (!outBinding) return kIOReturnBadArgument;
    *outBinding = GARTBinding {};
    if (alignment < kGpuPageBytes) alignment = kGpuPageBytes;
    if ((alignment & (alignment - 1ull)) != 0ull || sizeBytes == 0ull ||
        sizeBytes > UINT64_MAX - (alignment - 1ull)) {
        return kIOReturnBadArgument;
    }
    const uint64_t rounded = (sizeBytes + alignment - 1ull) & ~(alignment - 1ull);

    SysMem mem {};
    kern_return_t kr = sysmem_alloc(mem, rounded, alignment);
    if (kr != kIOReturnSuccess) return kr;

    kr = gart_bind_internal(dev, gart, mem.bus, rounded, alignment, outBinding);
    if (kr != kIOReturnSuccess) {
        sysmem_free(mem);
        *outBinding = GARTBinding {};
        return kr;
    }

    outBinding->sysmem = mem;
    outBinding->cpuAddr = mem.cpu;
    outBinding->ownsSysMem = true;
    return kIOReturnSuccess;
}

kern_return_t gart_unbind(DeviceContext &dev, GARTContext &gart,
                          GARTBinding *binding) {
    if (!binding) return kIOReturnBadArgument;
    if (binding->numGPUPages != 0u && gart.enabled && gart.gmc) {
        if (!gart_pt_span_fits(dev, gart, binding->gartOffset, binding->sizeBytes)) {
            return kIOReturnBadArgument;
        }
        const uint64_t basePte = binding->gartOffset / kGpuPageBytes;
        for (uint32_t i = 0; i < binding->numGPUPages; ++i) {
            WBAR0_64_WC(dev, gart.pageTableVRAMOffset + (basePte + i) * 8ull, 0ull);
        }
        const kern_return_t flushKr = gart_flush_tlbs(dev, gart);
        if (flushKr != kIOReturnSuccess) {
            return flushKr;
        }
    }
    if (binding->ownsSysMem) {
        sysmem_free(binding->sysmem);
    }
    *binding = GARTBinding {};
    return kIOReturnSuccess;
}

} // namespace amdgpu
