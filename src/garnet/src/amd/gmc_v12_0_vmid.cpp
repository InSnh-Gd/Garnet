// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GMC v12.0 companion helpers: HDP flush, GART bind for existing bus ranges,
// and VM L2 protection-fault diagnostics and clear pulse.

#include "amdgpu_gmc.h"

#include <IOKit/IOReturn.h>

#include "amdgpu_log.h"
#include "amdgpu_smu.h"
#include "garnet_dma_mapper.h"

namespace amdgpu {

IOLock *gMmhubInvalidateLock { nullptr };

kern_return_t gmc_hdp_flush(const DeviceContext &dev) {
    amdgpu_hdp_flush(dev);
    return kIOReturnSuccess;
}

kern_return_t gmc_bind_existing(DeviceContext &dev, GMCContext &gmc,
                                uint64_t phys_addr, uint64_t size_bytes,
                                uint64_t *out_mc_addr) {
    if (!gmc.inited || gmc.gart_pt_bus == 0ull || gmc.gart_size == 0ull) {
        return kIOReturnNotReady;
    }
    if (!out_mc_addr || phys_addr == 0ull || size_bytes == 0ull) {
        return kIOReturnBadArgument;
    }
    if ((phys_addr & (kAMDGPUGPUPageSize - 1u)) != 0ull) {
        return kIOReturnBadArgument;
    }

    const uint64_t alignedSize =
        (size_bytes + kAMDGPUGPUPageSize - 1ull) & ~static_cast<uint64_t>(kAMDGPUGPUPageSize - 1u);
    if (alignedSize < size_bytes) return kIOReturnBadArgument;

    constexpr uint64_t kDmaLimit = 1ULL << 44;
    if (phys_addr >= kDmaLimit || alignedSize > kDmaLimit - phys_addr) {
        return kIOReturnBadArgument;
    }

    if (gmc.gart_bump_offset < kAMDGPUGPUPageSize) {
        gmc.gart_bump_offset = kAMDGPUGPUPageSize;
    }
    if (gmc.gart_bump_offset + alignedSize > gmc.gart_size) {
        return kIOReturnNoSpace;
    }

    const uint64_t off      = gmc.gart_bump_offset;
    const uint64_t firstPte = off / kAMDGPUGPUPageSize;
    const uint64_t numPtes  = alignedSize / kAMDGPUGPUPageSize;

    for (uint64_t i = 0u; i < numPtes; ++i) {
        const uint64_t pa  = phys_addr + i * kAMDGPUGPUPageSize;
        const uint64_t pte = (pa & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(dev, gmc.gart_pt_vram_offset + (firstPte + i) * 8ull, pte);
    }
    storeFence();
    amdgpu_hdp_flush(dev);

    gmc.gart_bump_offset += alignedSize;
    *out_mc_addr = gmc.gart_start + off;
    return kIOReturnSuccess;
}

static void clear_hub_faults_awake(const DeviceContext &dev, const HubContext &h) {
    if (!h.inited || !dev.ip.isResolved(h.ip) || h.vm_l2_protection_fault_cntl == 0u) return;
    if (h.ip == IPBlock::GC && !dev.gfxoffAwakeForMmio()) return;
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_protection_fault_cntl);
    const uint32_t v = RREG32(dev, reg);
    WREG32(dev, reg, v | 1u);
    WREG32(dev, reg, v & ~1u);
}

static void clear_hub_faults(const DeviceContext &dev, const HubContext &h) {
    if (!h.inited || !dev.ip.isResolved(h.ip) || h.vm_l2_protection_fault_cntl == 0u) return;
    ScopedGfxOffGuard gfxGuard(dev, h.ip == IPBlock::GC);
    if (!gfxGuard.ok()) return;
    clear_hub_faults_awake(dev, h);
}

static void log_hub_faults(const DeviceContext &dev, const HubContext &h, const char *name) {
    if (!h.inited || !dev.ip.isResolved(h.ip) || h.vm_l2_protection_fault_status == 0u) return;
    ScopedGfxOffGuard gfxGuard(dev, h.ip == IPBlock::GC);
    if (!gfxGuard.ok()) return;
    const uint32_t st  = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_protection_fault_status));
    const uint32_t aLo = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_protection_fault_addr_lo));
    const uint32_t aHi = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_protection_fault_addr_hi));
    if (st != 0u && st != 0xFFFFFFFFu) {
        dma_telemetry_note_vm_fault();
        GMC_LOG("vm-fault(%s): status=%#010x addr=%#010x_%08x", name, st, aHi, aLo);
    }
}

void gmc_clear_vm_faults(const DeviceContext &dev, const GMCContext &gmc) {
    clear_hub_faults(dev, gmc.gfxhub);
    clear_hub_faults(dev, gmc.mmhub);
}

void gmc_clear_vm_faults_awake(const DeviceContext &dev, const GMCContext &gmc) {
    clear_hub_faults_awake(dev, gmc.gfxhub);
    clear_hub_faults_awake(dev, gmc.mmhub);
}

void gmc_log_vm_faults(const DeviceContext &dev, const GMCContext &gmc) {
    log_hub_faults(dev, gmc.gfxhub, "GFXHUB");
    log_hub_faults(dev, gmc.mmhub, "MMHUB");
}

} // namespace amdgpu
