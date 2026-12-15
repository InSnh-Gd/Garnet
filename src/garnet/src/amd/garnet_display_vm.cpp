// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_display_vm.cpp: Opt-in MMHUB VMID 15 4-level page-table diagnostic
// probe for RDNA 4 DCN HUBP.

#include "garnet_display_vm.h"
#include "garnet_display_vm_pure.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOReturn.h>

#include "amdgpu_gmc.h"
#include "amdgpu_log.h"
#include "amdgpu_regs.h"
#include "native_s1c.h"
#include "../dcn/dcn_display_pipe.h"

namespace amdgpu {

namespace {

constexpr uint32_t kLatchPollTries = 40u;
constexpr uint32_t kLatchPollUs    = 2000u; // 80 ms bounded wait (~5 vblanks @ 60 Hz)

bool wait_all_hubps_latched(const uint32_t *hubps, uint32_t nHubps, uint64_t expectedAddr) {
    for (uint32_t attempt = 0u; attempt < kLatchPollTries; ++attempt) {
        bool allLatched = true;
        for (uint32_t i = 0u; i < nHubps; ++i) {
            bool latched = false;
            if (!rdna4dcn::dispPollFlipStatus(hubps[i], expectedAddr, &latched, nullptr) || !latched) {
                allLatched = false;
                break;
            }
        }
        if (allLatched) return true;
        IODelay(kLatchPollUs);
    }
    return false;
}

uint32_t read_mmhub_fault_status(const DeviceContext &dev, const HubContext &mmhub) {
    if (!mmhub.inited || !dev.ip.isResolved(mmhub.ip) || mmhub.vm_l2_protection_fault_status == 0u) {
        return 0u;
    }
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, mmhub.ip, mmhub.base_idx, mmhub.vm_l2_protection_fault_status);
    return RREG32(dev, reg);
}

void clear_mmhub_fault_status(const DeviceContext &dev, const HubContext &mmhub) {
    if (!mmhub.inited || !dev.ip.isResolved(mmhub.ip) || mmhub.vm_l2_protection_fault_cntl == 0u) {
        return;
    }
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, mmhub.ip, mmhub.base_idx, mmhub.vm_l2_protection_fault_cntl);
    const uint32_t v = RREG32(dev, reg);
    if (v == 0xFFFFFFFFu) return;
    WREG32(dev, reg, v | 1u);
    WREG32(dev, reg, v & ~1u);
}

void write_mmhub_vmid15_regs(const DeviceContext &dev, const GMCContext &gmc,
                             uint64_t rootMc, uint64_t endPfn, bool enable) {
    const auto &hub = gmc.mmhub;
    constexpr uint32_t kVmid = garnetdispvm::kDisplayVmid;
    constexpr uint32_t kIdx  = kVmid - 1u;

    const uint32_t cntlReg  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_cntl) +
                              kIdx * hub.ctx_distance;
    const uint32_t baseLo   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_lo) +
                              kVmid * hub.ctx_addr_distance;
    const uint32_t baseHi   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_hi) +
                              kVmid * hub.ctx_addr_distance;
    const uint32_t startLo  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_lo) +
                              kIdx * hub.ctx_addr_distance;
    const uint32_t startHi  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_hi) +
                              kIdx * hub.ctx_addr_distance;
    const uint32_t endLo    = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_lo) +
                              kIdx * hub.ctx_addr_distance;
    const uint32_t endHi    = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_hi) +
                              kIdx * hub.ctx_addr_distance;

    WREG32(dev, baseLo, static_cast<uint32_t>(rootMc & 0xFFFFFFFFULL));
    WREG32(dev, baseHi, static_cast<uint32_t>(rootMc >> 32));
    WREG32(dev, startLo, 0u);
    WREG32(dev, startHi, 0u);
    WREG32(dev, endLo, static_cast<uint32_t>(endPfn & 0xFFFFFFFFULL));
    WREG32(dev, endHi, static_cast<uint32_t>(endPfn >> 32));

    const uint32_t curCntl = RREG32(dev, cntlReg);
    const uint32_t blockSz = (gmc.block_size >= 9u) ? (gmc.block_size - 9u) : 0u;
    const uint32_t nextCntl = garnetdispvm::build_context15_cntl(
        curCntl, gmc.num_level, blockSz, enable);
    WREG32(dev, cntlReg, nextCntl);
    (void)RREG32(dev, cntlReg);
}

} // namespace

DisplayVmProbeResult run_mmhub_vmid15_probe(BringupContext &ctx) {
    DisplayVmProbeResult res {};
    res.ran = true;

    if (!ctx.dev || !ctx.gmc.inited || !ctx.gmc.mmhub.inited || !ctx.gmc.mmhub.gart_enabled) {
        res.status = kIOReturnNotReady;
        res.reason = "gmc-mmhub-not-ready";
        return res;
    }

    rdna4dcn::DispPipeHwInfo hw {};
    if (!rdna4dcn::dispQueryPipeHw(0u, &hw) || !hw.ready ||
        hw.nHubps == 0u || hw.nHubps > 4u || hw.currentMc == 0ull) {
        res.status = kIOReturnNotReady;
        res.reason = "primary-pipe-not-ready";
        return res;
    }
    if (hw.sw != 0u || hw.dcc) {
        res.status = kIOReturnUnsupported;
        res.reason = "primary-not-linear";
        return res;
    }

    const uint64_t bppBytes = (hw.fmt == 25u) ? 8ull : 4ull;
    const uint64_t calcBytes = static_cast<uint64_t>(hw.pitchPx) * bppBytes * static_cast<uint64_t>(hw.height);
    const uint64_t surfaceBytes = (hw.fallbackBytes != 0ull && hw.fallbackBytes >= calcBytes)
                                      ? hw.fallbackBytes
                                      : calcBytes;

    garnetdispvm::PtLayout layout {};
    if (!garnetdispvm::compute_pt_layout(surfaceBytes, garnetdispvm::kMaxProbeSurfaceBytes, &layout)) {
        res.status = kIOReturnBadArgument;
        res.reason = "surface-layout-invalid";
        return res;
    }

    const uint64_t alignedBytes = layout.surfacePages * garnetdispvm::kPageSize;
    if (!garnetdispvm::vram_range_ok(hw.currentMc, alignedBytes, ctx.gmc.vram_start, ctx.gmc.real_vram_size)) {
        res.status = kIOReturnBadArgument;
        res.reason = "fb-outside-vram";
        return res;
    }

    VRAMAllocation ptAlloc {};
    if (!n1c_vram_alloc_excl(ctx, layout.totalPtBytes, garnetdispvm::kPageSize, &ptAlloc)) {
        res.status = kIOReturnNoMemory;
        res.reason = "vram-pt-alloc-failed";
        return res;
    }

    DeviceContext &dev = *ctx.dev;
    const uint64_t ptMcBase = ptAlloc.gpu_va;
    if (ptMcBase < ctx.gmc.vram_start ||
        (ptMcBase - ctx.gmc.vram_start) + layout.totalPtBytes > ctx.gmc.visible_vram_size) {
        n1c_vram_free_excl(ctx, ptAlloc);
        res.status = kIOReturnNoSpace;
        res.reason = "pt-outside-visible-vram";
        return res;
    }
    const uint64_t ptVramOff = ptMcBase - ctx.gmc.vram_start;
    res.ptBytes  = layout.totalPtBytes;
    res.probedVa = layout.vaBase;
    res.probedMc = hw.currentMc;

    // Zero all 4-level PT pages (PDB2=0, PDB1=1, PDB0=2, PTB[0..ptbPages-1]=3..).
    for (uint64_t off = 0ull; off < layout.totalPtBytes; off += 8ull) {
        WBAR0_64_WC(dev, ptVramOff + off, 0ull);
    }

    uint32_t idx[4] {};
    garnetdispvm::va_indices(layout.vaBase, idx);

    const uint64_t pdb2Off = ptVramOff + 0ull * garnetdispvm::kPageSize;
    const uint64_t pdb1Off = ptVramOff + 1ull * garnetdispvm::kPageSize;
    const uint64_t pdb0Off = ptVramOff + 2ull * garnetdispvm::kPageSize;
    const uint64_t pdb1Mc  = ptMcBase  + 1ull * garnetdispvm::kPageSize;
    const uint64_t pdb0Mc  = ptMcBase  + 2ull * garnetdispvm::kPageSize;

    uint64_t pde2 = 0ull;
    uint64_t pde1 = 0ull;
    bool ptOk = garnetdispvm::build_pde(pdb1Mc, ctx.gmc.vram_start, ctx.gmc.real_vram_size, &pde2) &&
                garnetdispvm::build_pde(pdb0Mc, ctx.gmc.vram_start, ctx.gmc.real_vram_size, &pde1);
    if (ptOk) {
        WBAR0_64_WC(dev, pdb2Off + static_cast<uint64_t>(idx[0]) * 8ull, pde2);
        WBAR0_64_WC(dev, pdb1Off + static_cast<uint64_t>(idx[1]) * 8ull, pde1);
    }

    for (uint64_t k = 0ull; ptOk && k < layout.ptbPages; ++k) {
        const uint64_t ptbMc  = ptMcBase  + (3ull + k) * garnetdispvm::kPageSize;
        const uint64_t ptbOff = ptVramOff + (3ull + k) * garnetdispvm::kPageSize;
        uint64_t pde0 = 0ull;
        if (!garnetdispvm::build_pde(ptbMc, ctx.gmc.vram_start, ctx.gmc.real_vram_size, &pde0)) {
            ptOk = false;
            break;
        }
        WBAR0_64_WC(dev, pdb0Off + static_cast<uint64_t>(idx[2] + k) * 8ull, pde0);

        const uint64_t firstPage = k * garnetdispvm::kEntriesPerPage;
        const uint64_t pageCount = (layout.surfacePages - firstPage < garnetdispvm::kEntriesPerPage)
                                       ? (layout.surfacePages - firstPage)
                                       : garnetdispvm::kEntriesPerPage;
        for (uint64_t j = 0ull; j < pageCount; ++j) {
            const uint64_t pageMc = hw.currentMc + (firstPage + j) * garnetdispvm::kPageSize;
            uint64_t pte = 0ull;
            if (!garnetdispvm::build_vram_leaf_pte(pageMc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                                   false /* linear probe */, &pte)) {
                ptOk = false;
                break;
            }
            WBAR0_64_WC(dev, ptbOff + j * 8ull, pte);
        }
    }

    if (!ptOk) {
        n1c_vram_free_excl(ctx, ptAlloc);
        res.status = kIOReturnBadArgument;
        res.reason = "pt-build-failed";
        return res;
    }

    storeFence();
    (void)gmc_hdp_flush(dev);

    // Clear stale MMHUB faults and HUBP underflow sticky bits prior to probe.
    clear_mmhub_fault_status(dev, ctx.gmc.mmhub);
    for (uint32_t i = 0u; i < hw.nHubps; ++i) {
        (void)rdna4dcn::dispReadHubpUnderflow(hw.hubps[i], nullptr, true);
    }

    const uint64_t endPfn = (ctx.gmc.max_pfn > 0ull) ? (ctx.gmc.max_pfn - 1ull) : layout.vaEndPfn;
    write_mmhub_vmid15_regs(dev, ctx.gmc, ptMcBase, endPfn, true);
    const kern_return_t flushKr = gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub,
                                                    garnetdispvm::kDisplayVmid, 0u);
    if (flushKr != kIOReturnSuccess) {
        write_mmhub_vmid15_regs(dev, ctx.gmc, 0ull, 0ull, false);
        n1c_vram_free_excl(ctx, ptAlloc);
        res.status = flushKr;
        res.reason = "mmhub-tlb-flush-failed";
        return res;
    }

    bool latchedVmid15 = false;
    const bool flipOk = rdna4dcn::dispProgramVmidFlip(hw.otg, hw.hubps, hw.nHubps,
                                                      layout.vaBase, garnetdispvm::kDisplayVmid);
    if (flipOk) {
        latchedVmid15 = wait_all_hubps_latched(hw.hubps, hw.nHubps, layout.vaBase);
        // Let HUBP scan one full frame through VMID 15 to catch any mid-frame fault or underflow.
        if (latchedVmid15) {
            IODelay(20000u);
        }
    }

    res.mmhubFaultStatus = read_mmhub_fault_status(dev, ctx.gmc.mmhub);
    uint32_t ufAcc = 0u;
    for (uint32_t i = 0u; i < hw.nHubps; ++i) {
        uint32_t uf = 0u;
        if (rdna4dcn::dispReadHubpUnderflow(hw.hubps[i], &uf, false)) {
            ufAcc |= uf;
        }
    }
    res.hubpUnderflow = ufAcc;

    // Always restore VMID 0 physical scanout before tearing down MMHUB VMID 15 PT!
    const bool revertOk = rdna4dcn::dispProgramVmidFlip(hw.otg, hw.hubps, hw.nHubps, hw.currentMc, 0u);
    const bool reverted = revertOk && wait_all_hubps_latched(hw.hubps, hw.nHubps, hw.currentMc);

    write_mmhub_vmid15_regs(dev, ctx.gmc, 0ull, 0ull, false);
    (void)gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, garnetdispvm::kDisplayVmid, 0u);
    if (res.mmhubFaultStatus != 0u && res.mmhubFaultStatus != 0xFFFFFFFFu) {
        gmc_log_vm_faults(dev, ctx.gmc);
        clear_mmhub_fault_status(dev, ctx.gmc.mmhub);
    }

    // Only free temporary PT VRAM if HUBP confirmed revert to VMID 0 (prevents DMA UAF).
    if (reverted) {
        n1c_vram_free_excl(ctx, ptAlloc);
    } else {
        AMDGPU_LOG("dispvm", "vmid15-probe: revert to VMID 0 not confirmed — keeping PT VRAM allocated");
    }

    const bool faultFree = (res.mmhubFaultStatus == 0u);
    if (flipOk && latchedVmid15 && faultFree && res.hubpUnderflow == 0u && reverted) {
        res.passed = true;
        res.status = kIOReturnSuccess;
        res.reason = "ok";
    } else if (!flipOk) {
        res.status = kIOReturnIOError;
        res.reason = "hubp-vmid15-flip-failed";
    } else if (!latchedVmid15) {
        res.status = kIOReturnTimeout;
        res.reason = "hubp-vmid15-latch-timeout";
    } else if (!faultFree) {
        res.status = kIOReturnError;
        res.reason = "mmhub-protection-fault";
    } else if (res.hubpUnderflow != 0u) {
        res.status = kIOReturnUnderrun;
        res.reason = "hubp-underflow";
    } else {
        res.status = kIOReturnTimeout;
        res.reason = "vmid0-revert-timeout";
    }

    AMDGPU_LOG("dispvm",
               "vmid15-probe: %s reason=%s va=0x%llx mc=0x%llx ptBytes=%llu mmhubPF=0x%x hubpUF=0x%x reverted=%u",
               res.passed ? "PASS" : "FAIL", res.reason,
               static_cast<unsigned long long>(res.probedVa),
               static_cast<unsigned long long>(res.probedMc),
               static_cast<unsigned long long>(res.ptBytes),
               res.mmhubFaultStatus, res.hubpUnderflow, reverted ? 1u : 0u);
    return res;
}

} // namespace amdgpu
