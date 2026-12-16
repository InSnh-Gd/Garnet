// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_display_vm.cpp: Opt-in MMHUB VMID 15 4-level page-table diagnostic
// probe for RDNA 4 DCN HUBP.

#include "garnet_display_vm.h"
#include "garnet_display_vm_pure.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>

#include "amdgpu_gmc.h"
#include "amdgpu_log.h"
#include "amdgpu_regs.h"
#include "garnet_submit_internal.hpp"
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
                             uint64_t rootWalkerPa, uint64_t endPfn, bool enable) {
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

    const uint64_t baseRegVal = enable ? ((rootWalkerPa & garnetdispvm::kPteAddrMask) | garnetdispvm::kPteValid)
                                       : 0ull;
    WREG32(dev, baseLo, static_cast<uint32_t>(baseRegVal & 0xFFFFFFFFULL));
    WREG32(dev, baseHi, static_cast<uint32_t>(baseRegVal >> 32));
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

struct DisplayVmLiveState {
    IOLock                          *lock       { nullptr };
    bool                             rootReady  { false };
    VRAMAllocation                   rootPt     {};
    VRAMAllocation                   slotPtb[garnetdispvm::kMaxDisplayVmSlots] {};
    garnetdispvm::DisplayVmSlotTable table      {};
};

DisplayVmLiveState gDispVm {};

IOLock *display_vm_lock() {
    IOLock *lk = __atomic_load_n(&gDispVm.lock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *fresh = IOLockAlloc();
        if (fresh && !OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void *volatile *>(&gDispVm.lock))) {
            IOLockFree(fresh);
        }
        lk = __atomic_load_n(&gDispVm.lock, __ATOMIC_ACQUIRE);
    }
    return lk;
}

bool ensure_live_root_locked(BringupContext &ctx) {
    if (gDispVm.rootReady) return true;
    if (!ctx.dev || !ctx.gmc.inited || !ctx.gmc.mmhub.inited || !ctx.gmc.mmhub.gart_enabled) {
        return false;
    }
    constexpr uint64_t kRootBytes = static_cast<uint64_t>(garnetdispvm::kDisplayVmRootPages) *
                                    garnetdispvm::kPageSize;
    VRAMAllocation alloc {};
    if (!n1c_vram_alloc_excl(ctx, kRootBytes, garnetdispvm::kPageSize, &alloc)) {
        return false;
    }
    const uint64_t rootMc = alloc.gpu_va;
    if (rootMc < ctx.gmc.vram_start ||
        (rootMc - ctx.gmc.vram_start) + kRootBytes > ctx.gmc.visible_vram_size) {
        n1c_vram_free_excl(ctx, alloc);
        return false;
    }
    DeviceContext &dev = *ctx.dev;
    const uint64_t rootVramOff = rootMc - ctx.gmc.vram_start;
    for (uint64_t off = 0ull; off < kRootBytes; off += 8ull) {
        WBAR0_64_WC(dev, rootVramOff + off, 0ull);
    }

    uint32_t baseIdx[4] {};
    garnetdispvm::va_indices(garnetdispvm::kDisplayVaBase, baseIdx);

    const uint64_t pdb1Mc  = rootMc + 1ull * garnetdispvm::kPageSize;
    const uint64_t pdb0Mc0 = rootMc + 2ull * garnetdispvm::kPageSize;
    const uint64_t pdb0Mc1 = rootMc + 3ull * garnetdispvm::kPageSize;

    uint64_t rootPa = 0ull;
    uint64_t pde2 = 0ull, pde1_0 = 0ull, pde1_1 = 0ull;
    const bool ok =
        garnetdispvm::vram_mc_to_walker_pa(rootMc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                           ctx.gmc.vram_base_offset, &rootPa) &&
        garnetdispvm::build_pde_walker(pdb1Mc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                       ctx.gmc.vram_base_offset, &pde2) &&
        garnetdispvm::build_pde_walker(pdb0Mc0, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                       ctx.gmc.vram_base_offset, &pde1_0) &&
        garnetdispvm::build_pde_walker(pdb0Mc1, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                       ctx.gmc.vram_base_offset, &pde1_1);
    if (!ok) {
        n1c_vram_free_excl(ctx, alloc);
        return false;
    }

    WBAR0_64_WC(dev, rootVramOff + 0ull * garnetdispvm::kPageSize + static_cast<uint64_t>(baseIdx[0]) * 8ull, pde2);
    WBAR0_64_WC(dev, rootVramOff + 1ull * garnetdispvm::kPageSize + static_cast<uint64_t>(baseIdx[1]) * 8ull, pde1_0);
    WBAR0_64_WC(dev, rootVramOff + 1ull * garnetdispvm::kPageSize + static_cast<uint64_t>(baseIdx[1] + 1u) * 8ull, pde1_1);

    storeFence();
    (void)gmc_hdp_flush(dev);

    const uint64_t endPfn = (ctx.gmc.max_pfn > 0ull) ? (ctx.gmc.max_pfn - 1ull) : ((1ULL << 48) >> 12) - 1ull;
    const uint64_t sysLow  = (ctx.gmc.agp_end > 0ull && ctx.gmc.agp_start < ctx.gmc.vram_start)
                                 ? ctx.gmc.agp_start : ctx.gmc.vram_start;
    const uint64_t sysHigh = (ctx.gmc.agp_end > ctx.gmc.vram_end) ? ctx.gmc.agp_end : ctx.gmc.vram_end;
    rdna4dcn::dispSetVmSystemAperture(sysLow, sysHigh);

    const uint32_t blockSz = (ctx.gmc.block_size >= 9u) ? (ctx.gmc.block_size - 9u) : 0u;
    write_mmhub_vmid15_regs(dev, ctx.gmc, rootPa, endPfn, true);
    const bool dcnCtxOk = rdna4dcn::dispProgramDcnVmContext15(
        rootPa, 0ull, endPfn, ctx.gmc.num_level, blockSz, true);
    if (!dcnCtxOk ||
        gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, garnetdispvm::kDisplayVmid, 0u) != kIOReturnSuccess) {
        (void)rdna4dcn::dispProgramDcnVmContext15(0ull, 0ull, 0ull, 0u, 0u, false);
        write_mmhub_vmid15_regs(dev, ctx.gmc, 0ull, 0ull, false);
        n1c_vram_free_excl(ctx, alloc);
        return false;
    }

    gDispVm.rootPt = alloc;
    gDispVm.rootReady = true;
    AMDGPU_LOG("dispvm", "MMHUB VMID 15 live display VM ready (rootMc=%#llx rootPa=%#llx slots=%u)",
               static_cast<unsigned long long>(rootMc),
               static_cast<unsigned long long>(rootPa),
               garnetdispvm::kMaxDisplayVmSlots);
    return true;
}

void write_slot_pde0_entries_locked(const BringupContext &ctx, uint32_t slotIdx,
                                    uint64_t ptbMcBase, uint32_t ptbPages, bool clear) {
    if (!ctx.dev || !gDispVm.rootReady || slotIdx >= garnetdispvm::kMaxDisplayVmSlots) return;
    const uint32_t pdb0Page  = garnetdispvm::slot_pdb0_page(slotIdx);
    const uint32_t pde0Start = garnetdispvm::slot_pde0_start(slotIdx);
    const uint64_t pdb0Off   = (gDispVm.rootPt.gpu_va - ctx.gmc.vram_start) +
                               static_cast<uint64_t>(2u + pdb0Page) * garnetdispvm::kPageSize;
    const uint32_t count = (ptbPages <= garnetdispvm::kDisplayVmPde0PerSlot)
                               ? ptbPages
                               : garnetdispvm::kDisplayVmPde0PerSlot;
    for (uint32_t k = 0u; k < count; ++k) {
        uint64_t pde0 = 0ull;
        if (!clear) {
            const uint64_t ptbMc = ptbMcBase + static_cast<uint64_t>(k) * garnetdispvm::kPageSize;
            (void)garnetdispvm::build_pde_walker(ptbMc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                                 ctx.gmc.vram_base_offset, &pde0);
        }
        WBAR0_64_WC(*ctx.dev, pdb0Off + static_cast<uint64_t>(pde0Start + k) * 8ull, pde0);
    }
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

    uint64_t rootPa = 0ull;
    uint64_t pde2 = 0ull;
    uint64_t pde1 = 0ull;
    bool ptOk =
        garnetdispvm::vram_mc_to_walker_pa(ptMcBase, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                           ctx.gmc.vram_base_offset, &rootPa) &&
        garnetdispvm::build_pde_walker(pdb1Mc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                       ctx.gmc.vram_base_offset, &pde2) &&
        garnetdispvm::build_pde_walker(pdb0Mc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                       ctx.gmc.vram_base_offset, &pde1);
    if (ptOk) {
        WBAR0_64_WC(dev, pdb2Off + static_cast<uint64_t>(idx[0]) * 8ull, pde2);
        WBAR0_64_WC(dev, pdb1Off + static_cast<uint64_t>(idx[1]) * 8ull, pde1);
    }

    for (uint64_t k = 0ull; ptOk && k < layout.ptbPages; ++k) {
        const uint64_t ptbMc  = ptMcBase  + (3ull + k) * garnetdispvm::kPageSize;
        const uint64_t ptbOff = ptVramOff + (3ull + k) * garnetdispvm::kPageSize;
        uint64_t pde0 = 0ull;
        if (!garnetdispvm::build_pde_walker(ptbMc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                            ctx.gmc.vram_base_offset, &pde0)) {
            ptOk = false;
            break;
        }
        WBAR0_64_WC(dev, pdb0Off + static_cast<uint64_t>(idx[2] + k) * 8ull, pde0);

        const uint64_t firstPage = k * garnetdispvm::kEntriesPerPage;
        const uint64_t pageCount = (layout.surfacePages - firstPage < garnetdispvm::kEntriesPerPage)
                                       ? (layout.surfacePages - firstPage)
                                       : garnetdispvm::kEntriesPerPage;
        for (uint64_t j = 0ull; j < pageCount; ++j) {
            const uint64_t pageOffBytes = (firstPage + j) * garnetdispvm::kPageSize;
            const uint64_t pageMc = hw.currentMc + pageOffBytes;
            const bool frag256k = garnetdispvm::page_uses_256k_frag(hw.currentMc, alignedBytes, pageOffBytes);
            uint64_t pte = 0ull;
            if (!garnetdispvm::build_vram_leaf_pte_walker(pageMc, ctx.gmc.vram_start,
                                                          ctx.gmc.real_vram_size,
                                                          ctx.gmc.vram_base_offset,
                                                          false /* linear probe */, &pte, frag256k)) {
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

    // Clear stale MMHUB/DCN VM faults and HUBP underflow sticky bits prior to probe.
    clear_mmhub_fault_status(dev, ctx.gmc.mmhub);
    (void)rdna4dcn::dispReadDcnVmFault(nullptr, nullptr, /*clearStatus=*/true);
    for (uint32_t i = 0u; i < hw.nHubps; ++i) {
        (void)rdna4dcn::dispReadHubpUnderflow(hw.hubps[i], nullptr, true);
    }

    const uint64_t sysLow  = (ctx.gmc.agp_end > 0ull && ctx.gmc.agp_start < ctx.gmc.vram_start)
                                 ? ctx.gmc.agp_start : ctx.gmc.vram_start;
    const uint64_t sysHigh = (ctx.gmc.agp_end > ctx.gmc.vram_end) ? ctx.gmc.agp_end : ctx.gmc.vram_end;
    rdna4dcn::dispSetVmSystemAperture(sysLow, sysHigh);

    const uint8_t probeFrag = garnetdispvm::surface_uses_256k_frag(hw.currentMc, alignedBytes) ? 6u : 0u;
    rdna4dcn::DispHubpVmSaved savedVmRegs[4] {};
    if (!rdna4dcn::dispProgramHubpVmRegs(hw.hubps, hw.nHubps, sysLow, sysHigh,
                                         /*programVmpg=*/true, probeFrag, savedVmRegs)) {
        n1c_vram_free_excl(ctx, ptAlloc);
        res.status = kIOReturnIOError;
        res.reason = "hubp-vm-regs-failed";
        return res;
    }

    const uint64_t endPfn = (ctx.gmc.max_pfn > 0ull) ? (ctx.gmc.max_pfn - 1ull) : layout.vaEndPfn;
    const uint32_t blockSz = (ctx.gmc.block_size >= 9u) ? (ctx.gmc.block_size - 9u) : 0u;
    write_mmhub_vmid15_regs(dev, ctx.gmc, rootPa, endPfn, true);
    const bool dcnCtxOk = rdna4dcn::dispProgramDcnVmContext15(
        rootPa, 0ull, endPfn, ctx.gmc.num_level, blockSz, true);
    const kern_return_t flushKr = dcnCtxOk
        ? gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, garnetdispvm::kDisplayVmid, 0u)
        : kIOReturnIOError;
    if (!dcnCtxOk || flushKr != kIOReturnSuccess) {
        (void)rdna4dcn::dispProgramDcnVmContext15(0ull, 0ull, 0ull, 0u, 0u, false);
        write_mmhub_vmid15_regs(dev, ctx.gmc, 0ull, 0ull, false);
        (void)rdna4dcn::dispRestoreHubpVmRegs(hw.hubps, hw.nHubps, savedVmRegs);
        n1c_vram_free_excl(ctx, ptAlloc);
        res.status = flushKr;
        res.reason = dcnCtxOk ? "mmhub-tlb-flush-failed" : "dcn-vm-ctx15-failed";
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
    (void)rdna4dcn::dispReadDcnVmFault(&res.dcnVmFaultStatus, &res.dcnVmFaultAddr, /*clearStatus=*/false);
    uint32_t ufAcc = 0u;
    for (uint32_t i = 0u; i < hw.nHubps; ++i) {
        uint32_t uf = 0u;
        if (rdna4dcn::dispReadHubpUnderflow(hw.hubps[i], &uf, false)) {
            ufAcc |= uf;
        }
    }
    res.hubpUnderflow = ufAcc;

    // Always restore VMID 0 physical scanout before tearing down MMHUB/DCN VMID 15 PT.
    const bool revertOk = rdna4dcn::dispProgramVmidFlip(hw.otg, hw.hubps, hw.nHubps, hw.currentMc, 0u);
    const bool reverted = revertOk && wait_all_hubps_latched(hw.hubps, hw.nHubps, hw.currentMc);

    // Only tear down VMID 15 contexts, flush TLB, and restore HUBP VM regs if HUBP confirmed
    // revert to VMID 0; tearing down while HUBP still scans VMID 15 causes continuous faults.
    if (reverted) {
        (void)rdna4dcn::dispProgramDcnVmContext15(0ull, 0ull, 0ull, 0u, 0u, false);
        write_mmhub_vmid15_regs(dev, ctx.gmc, 0ull, 0ull, false);
        (void)gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, garnetdispvm::kDisplayVmid, 0u);
        (void)rdna4dcn::dispRestoreHubpVmRegs(hw.hubps, hw.nHubps, savedVmRegs);
    }
    if (res.mmhubFaultStatus != 0u && res.mmhubFaultStatus != 0xFFFFFFFFu) {
        gmc_log_vm_faults(dev, ctx.gmc);
        clear_mmhub_fault_status(dev, ctx.gmc.mmhub);
    }
    if (res.dcnVmFaultStatus != 0u && res.dcnVmFaultStatus != 0xFFFFFFFFu) {
        (void)rdna4dcn::dispReadDcnVmFault(nullptr, nullptr, /*clearStatus=*/true);
    }

    // Only free temporary PT VRAM if HUBP confirmed revert to VMID 0 (prevents DMA UAF).
    if (reverted) {
        n1c_vram_free_excl(ctx, ptAlloc);
    } else {
        AMDGPU_LOG("dispvm", "vmid15-probe: revert to VMID 0 not confirmed — keeping VMID 15 context and PT VRAM live");
    }

    const bool faultFree = (res.mmhubFaultStatus == 0u && res.dcnVmFaultStatus == 0u);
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
    } else if (res.mmhubFaultStatus != 0u) {
        res.status = kIOReturnError;
        res.reason = "mmhub-protection-fault";
    } else if (res.dcnVmFaultStatus != 0u) {
        res.status = kIOReturnError;
        res.reason = "dcn-vm-fault";
    } else if (res.hubpUnderflow != 0u) {
        res.status = kIOReturnUnderrun;
        res.reason = "hubp-underflow";
    } else {
        res.status = kIOReturnTimeout;
        res.reason = "vmid0-revert-timeout";
    }

    AMDGPU_LOG("dispvm",
               "vmid15-probe: %s reason=%s va=0x%llx mc=0x%llx ptBytes=%llu mmhubPF=0x%x dcnVF=0x%x(addr=0x%llx) hubpUF=0x%x reverted=%u",
               res.passed ? "PASS" : "FAIL", res.reason,
               static_cast<unsigned long long>(res.probedVa),
               static_cast<unsigned long long>(res.probedMc),
               static_cast<unsigned long long>(res.ptBytes),
               res.mmhubFaultStatus, res.dcnVmFaultStatus,
               static_cast<unsigned long long>(res.dcnVmFaultAddr),
               res.hubpUnderflow, reverted ? 1u : 0u);
    return res;
}

bool display_vm_dcc_scanout_enabled() {
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-dcc-scanout", &arg, sizeof(arg));
    if (!garnetdispvm::dcc_scanout_boot_enabled(present, arg)) return false;
    if (!rdna4dcn::dispTiledScanoutEnabled()) return false;
    return n1c_dcc_on();
}

bool display_vm_map_vram_bo(uint64_t boToken, uint64_t vramMc, uint64_t sizeBytes,
                            bool enableDcc, uint64_t *outGpuVa) {
    if (outGpuVa) *outGpuVa = 0ull;
    if (!outGpuVa || boToken == 0ull || sizeBytes == 0ull) return false;
    if (!gCtx || !gCtx->dev || !gCtx->gmc.inited || !gCtx->gmc.mmhub.inited ||
        !gCtx->gmc.mmhub.gart_enabled || n1c_hung()) {
        return false;
    }

    IOLock *lk = display_vm_lock();
    if (!lk) return false;
    IOLockLock(lk);

    BringupContext &ctx = *gCtx;
    DeviceContext &dev = *ctx.dev;
    if (!ensure_live_root_locked(ctx)) {
        IOLockUnlock(lk);
        return false;
    }

    auto unmapSlotPtbLocked = [&](uint32_t sIdx, uint32_t sPtbPages) -> bool {
        write_slot_pde0_entries_locked(ctx, sIdx, 0ull, sPtbPages, /*clear=*/true);
        storeFence();
        (void)gmc_hdp_flush(dev);
        const kern_return_t fl = gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub,
                                                   garnetdispvm::kDisplayVmid, 0u);
        if (fl == kIOReturnSuccess && gDispVm.slotPtb[sIdx].size != 0ull) {
            n1c_vram_free_excl(ctx, gDispVm.slotPtb[sIdx]);
            gDispVm.slotPtb[sIdx] = VRAMAllocation {};
            return true;
        }
        gDispVm.slotPtb[sIdx] = VRAMAllocation {};
        return fl == kIOReturnSuccess;
    };

    uint32_t victimIdx = 0u, victimPtb = 0u;
    if (gDispVm.table.find_evict_victim(boToken, vramMc, sizeBytes, enableDcc, &victimIdx, &victimPtb)) {
        bool victimUnmap = false;
        uint32_t consumedPtb = 0u;
        if (gDispVm.table.consume_evict_victim(victimIdx, false, &victimUnmap, &consumedPtb) && victimUnmap) {
            if (!unmapSlotPtbLocked(victimIdx, consumedPtb)) {
                gDispVm.table.slots[victimIdx].state = garnetdispvm::DisplayVmSlotState::kQuarantined;
                ++gDispVm.table.quarantinedCount;
            }
        }
    }

    uint32_t slotIdx = 0u;
    uint64_t gpuVa = 0ull;
    uint32_t ptbPages = 0u;
    bool isNew = false;
    if (!gDispVm.table.acquire_or_alloc(boToken, vramMc, sizeBytes, enableDcc,
                                        ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                        &slotIdx, &gpuVa, &ptbPages, &isNew)) {
        IOLockUnlock(lk);
        return false;
    }
    if (!isNew) {
        *outGpuVa = gpuVa;
        IOLockUnlock(lk);
        return true;
    }

    const uint64_t ptbBytes = static_cast<uint64_t>(ptbPages) * garnetdispvm::kPageSize;
    VRAMAllocation ptbAlloc {};
    if (!n1c_vram_alloc_excl(ctx, ptbBytes, garnetdispvm::kPageSize, &ptbAlloc)) {
        gDispVm.table.abort_new_slot(slotIdx);
        IOLockUnlock(lk);
        return false;
    }
    const uint64_t ptbMcBase = ptbAlloc.gpu_va;
    if (ptbMcBase < ctx.gmc.vram_start ||
        (ptbMcBase - ctx.gmc.vram_start) + ptbBytes > ctx.gmc.visible_vram_size) {
        n1c_vram_free_excl(ctx, ptbAlloc);
        gDispVm.table.abort_new_slot(slotIdx);
        IOLockUnlock(lk);
        return false;
    }

    const uint64_t ptbVramOff = ptbMcBase - ctx.gmc.vram_start;
    for (uint64_t off = 0ull; off < ptbBytes; off += 8ull) {
        WBAR0_64_WC(dev, ptbVramOff + off, 0ull);
    }

    const uint64_t alignedBytes = (sizeBytes + garnetdispvm::kPageMask) & ~garnetdispvm::kPageMask;
    const uint64_t surfacePages = alignedBytes / garnetdispvm::kPageSize;
    bool ptOk = true;
    for (uint32_t k = 0u; ptOk && k < ptbPages; ++k) {
        const uint64_t pageOff = ptbVramOff + static_cast<uint64_t>(k) * garnetdispvm::kPageSize;
        const uint64_t firstPage = static_cast<uint64_t>(k) * garnetdispvm::kEntriesPerPage;
        const uint64_t pageCount = (surfacePages - firstPage < garnetdispvm::kEntriesPerPage)
                                       ? (surfacePages - firstPage)
                                       : garnetdispvm::kEntriesPerPage;
        for (uint64_t j = 0ull; j < pageCount; ++j) {
            const uint64_t pageOffBytes = (firstPage + j) * garnetdispvm::kPageSize;
            const uint64_t pageMc = vramMc + pageOffBytes;
            const bool frag256k = garnetdispvm::page_uses_256k_frag(vramMc, alignedBytes, pageOffBytes);
            uint64_t pte = 0ull;
            if (!garnetdispvm::build_vram_leaf_pte_walker(pageMc, ctx.gmc.vram_start,
                                                          ctx.gmc.real_vram_size,
                                                          ctx.gmc.vram_base_offset,
                                                          enableDcc, &pte, frag256k)) {
                ptOk = false;
                break;
            }
            WBAR0_64_WC(dev, pageOff + j * 8ull, pte);
        }
    }

    if (!ptOk) {
        n1c_vram_free_excl(ctx, ptbAlloc);
        gDispVm.table.abort_new_slot(slotIdx);
        IOLockUnlock(lk);
        return false;
    }

    write_slot_pde0_entries_locked(ctx, slotIdx, ptbMcBase, ptbPages, /*clear=*/false);
    storeFence();
    (void)gmc_hdp_flush(dev);

    const kern_return_t fl = gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub,
                                               garnetdispvm::kDisplayVmid, 0u);
    if (fl != kIOReturnSuccess) {
        write_slot_pde0_entries_locked(ctx, slotIdx, 0ull, ptbPages, /*clear=*/true);
        storeFence();
        (void)gmc_hdp_flush(dev);
        n1c_vram_free_excl(ctx, ptbAlloc);
        gDispVm.table.abort_new_slot(slotIdx);
        IOLockUnlock(lk);
        return false;
    }

    gDispVm.slotPtb[slotIdx] = ptbAlloc;
    *outGpuVa = gpuVa;
    IOLockUnlock(lk);
    return true;
}

static void unmap_and_free_slot_locked(uint32_t slotIdx, uint32_t ptbPages) {
    if (!gCtx || !gCtx->dev || !gDispVm.rootReady) return;
    write_slot_pde0_entries_locked(*gCtx, slotIdx, 0ull, ptbPages, /*clear=*/true);
    storeFence();
    (void)gmc_hdp_flush(*gCtx->dev);
    const kern_return_t fl = gmc_flush_gpu_tlb(*gCtx->dev, gCtx->gmc, gCtx->gmc.mmhub,
                                               garnetdispvm::kDisplayVmid, 0u);
    if (fl == kIOReturnSuccess && gDispVm.slotPtb[slotIdx].size != 0ull) {
        n1c_vram_free_excl(*gCtx, gDispVm.slotPtb[slotIdx]);
        gDispVm.slotPtb[slotIdx] = VRAMAllocation {};
    } else if (fl != kIOReturnSuccess) {
        // Failed TLB flush: quarantine PT VRAM safely (no DMA UAF).
        gDispVm.slotPtb[slotIdx] = VRAMAllocation {};
    }
}

void display_vm_unmap_vram_bo(uint64_t boToken, bool leak) {
    if (boToken == 0ull) return;
    IOLock *lk = __atomic_load_n(&gDispVm.lock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);

    uint32_t slotIdx = 0u;
    bool needsUnmap = false;
    uint32_t ptbPages = 0u;
    // Keep retired BOs cached (evictOnZero=false) until BO destruction or LRU eviction.
    if (!gDispVm.table.release(boToken, leak || n1c_hung(), &slotIdx, &needsUnmap, &ptbPages,
                               /*evictOnZero=*/false)) {
        IOLockUnlock(lk);
        return;
    }
    if (needsUnmap) {
        unmap_and_free_slot_locked(slotIdx, ptbPages);
    }
    IOLockUnlock(lk);
}

void display_vm_evict_vram_bo(uint64_t boToken, bool leak) {
    if (boToken == 0ull) return;
    IOLock *lk = __atomic_load_n(&gDispVm.lock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);

    uint32_t slotIdx = 0u;
    bool needsUnmap = false;
    uint32_t ptbPages = 0u;
    if (gDispVm.table.evict_cached(boToken, leak || n1c_hung(), &slotIdx, &needsUnmap, &ptbPages) &&
        needsUnmap) {
        unmap_and_free_slot_locked(slotIdx, ptbPages);
    }
    IOLockUnlock(lk);
}

uint32_t display_vm_read_mmhub_fault_status() {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.inited || !gCtx->gmc.mmhub.inited) return 0u;
    return read_mmhub_fault_status(*gCtx->dev, gCtx->gmc.mmhub);
}

bool display_vm_s3_resume(BringupContext &ctx) {
    IOLock *lk = __atomic_load_n(&gDispVm.lock, __ATOMIC_ACQUIRE);
    if (!lk) return true;
    IOLockLock(lk);
    if (!gDispVm.rootReady) {
        IOLockUnlock(lk);
        return true;
    }
    if (!ctx.dev || !ctx.gmc.inited || !ctx.gmc.mmhub.inited ||
        !ctx.gmc.mmhub.gart_enabled || gDispVm.rootPt.size == 0ull) {
        gDispVm.rootReady = false;
        gDispVm.table.reset_all();
        IOLockUnlock(lk);
        return false;
    }

    constexpr uint64_t kRootBytes = static_cast<uint64_t>(garnetdispvm::kDisplayVmRootPages) *
                                    garnetdispvm::kPageSize;
    const uint64_t rootMc = gDispVm.rootPt.gpu_va;
    if (rootMc < ctx.gmc.vram_start ||
        (rootMc - ctx.gmc.vram_start) + kRootBytes > ctx.gmc.visible_vram_size) {
        gDispVm.rootReady = false;
        gDispVm.table.reset_all();
        IOLockUnlock(lk);
        return false;
    }

    DeviceContext &dev = *ctx.dev;
    const uint64_t rootVramOff = rootMc - ctx.gmc.vram_start;
    for (uint64_t off = 0ull; off < kRootBytes; off += 8ull) {
        WBAR0_64_WC(dev, rootVramOff + off, 0ull);
    }

    uint32_t baseIdx[4] {};
    garnetdispvm::va_indices(garnetdispvm::kDisplayVaBase, baseIdx);
    const uint64_t pdb1Mc  = rootMc + 1ull * garnetdispvm::kPageSize;
    const uint64_t pdb0Mc0 = rootMc + 2ull * garnetdispvm::kPageSize;
    const uint64_t pdb0Mc1 = rootMc + 3ull * garnetdispvm::kPageSize;

    uint64_t rootPa = 0ull;
    uint64_t pde2 = 0ull, pde1_0 = 0ull, pde1_1 = 0ull;
    bool ok =
        garnetdispvm::vram_mc_to_walker_pa(rootMc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                           ctx.gmc.vram_base_offset, &rootPa) &&
        garnetdispvm::build_pde_walker(pdb1Mc, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                       ctx.gmc.vram_base_offset, &pde2) &&
        garnetdispvm::build_pde_walker(pdb0Mc0, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                       ctx.gmc.vram_base_offset, &pde1_0) &&
        garnetdispvm::build_pde_walker(pdb0Mc1, ctx.gmc.vram_start, ctx.gmc.real_vram_size,
                                       ctx.gmc.vram_base_offset, &pde1_1);
    if (ok) {
        WBAR0_64_WC(dev, rootVramOff + 0ull * garnetdispvm::kPageSize + static_cast<uint64_t>(baseIdx[0]) * 8ull, pde2);
        WBAR0_64_WC(dev, rootVramOff + 1ull * garnetdispvm::kPageSize + static_cast<uint64_t>(baseIdx[1]) * 8ull, pde1_0);
        WBAR0_64_WC(dev, rootVramOff + 1ull * garnetdispvm::kPageSize + static_cast<uint64_t>(baseIdx[1] + 1u) * 8ull, pde1_1);
    }

    uint32_t restoredSlots = 0u;
    for (uint32_t s = 0u; ok && s < garnetdispvm::kMaxDisplayVmSlots; ++s) {
        const auto &slot = gDispVm.table.slots[s];
        if (slot.state != garnetdispvm::DisplayVmSlotState::kActive) continue;
        const VRAMAllocation &ptbAlloc = gDispVm.slotPtb[s];
        const uint64_t ptbBytes = static_cast<uint64_t>(slot.ptbPages) * garnetdispvm::kPageSize;
        if (ptbAlloc.size < ptbBytes || ptbAlloc.gpu_va < ctx.gmc.vram_start ||
            (ptbAlloc.gpu_va - ctx.gmc.vram_start) + ptbBytes > ctx.gmc.visible_vram_size) {
            ok = false;
            break;
        }
        const uint64_t ptbVramOff = ptbAlloc.gpu_va - ctx.gmc.vram_start;
        for (uint64_t off = 0ull; off < ptbBytes; off += 8ull) {
            WBAR0_64_WC(dev, ptbVramOff + off, 0ull);
        }
        const uint64_t alignedBytes = (slot.sizeBytes + garnetdispvm::kPageMask) & ~garnetdispvm::kPageMask;
        const uint64_t surfacePages = alignedBytes / garnetdispvm::kPageSize;
        for (uint32_t k = 0u; ok && k < slot.ptbPages; ++k) {
            const uint64_t pageOff = ptbVramOff + static_cast<uint64_t>(k) * garnetdispvm::kPageSize;
            const uint64_t firstPage = static_cast<uint64_t>(k) * garnetdispvm::kEntriesPerPage;
            const uint64_t pageCount = (surfacePages - firstPage < garnetdispvm::kEntriesPerPage)
                                           ? (surfacePages - firstPage)
                                           : garnetdispvm::kEntriesPerPage;
            for (uint64_t j = 0ull; j < pageCount; ++j) {
                const uint64_t pageOffBytes = (firstPage + j) * garnetdispvm::kPageSize;
                const uint64_t pageMc = slot.vramMc + pageOffBytes;
                const bool frag256k = garnetdispvm::page_uses_256k_frag(slot.vramMc, alignedBytes, pageOffBytes);
                uint64_t pte = 0ull;
                if (!garnetdispvm::build_vram_leaf_pte_walker(pageMc, ctx.gmc.vram_start,
                                                              ctx.gmc.real_vram_size,
                                                              ctx.gmc.vram_base_offset,
                                                              slot.enableDcc, &pte, frag256k)) {
                    ok = false;
                    break;
                }
                WBAR0_64_WC(dev, pageOff + j * 8ull, pte);
            }
        }
        if (ok) {
            write_slot_pde0_entries_locked(ctx, s, ptbAlloc.gpu_va, slot.ptbPages, /*clear=*/false);
            ++restoredSlots;
        }
    }

    if (ok) {
        storeFence();
        (void)gmc_hdp_flush(dev);

        const uint64_t endPfn = (ctx.gmc.max_pfn > 0ull)
                                    ? (ctx.gmc.max_pfn - 1ull)
                                    : ((1ULL << 48) >> 12) - 1ull;
        const uint64_t sysLow  = (ctx.gmc.agp_end > 0ull && ctx.gmc.agp_start < ctx.gmc.vram_start)
                                     ? ctx.gmc.agp_start : ctx.gmc.vram_start;
        const uint64_t sysHigh = (ctx.gmc.agp_end > ctx.gmc.vram_end) ? ctx.gmc.agp_end : ctx.gmc.vram_end;
        rdna4dcn::dispSetVmSystemAperture(sysLow, sysHigh);

        const uint32_t blockSz = (ctx.gmc.block_size >= 9u) ? (ctx.gmc.block_size - 9u) : 0u;
        write_mmhub_vmid15_regs(dev, ctx.gmc, rootPa, endPfn, true);
        const bool dcnCtxOk = rdna4dcn::dispProgramDcnVmContext15(
            rootPa, 0ull, endPfn, ctx.gmc.num_level, blockSz, true);
        if (!dcnCtxOk ||
            gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, garnetdispvm::kDisplayVmid, 0u) != kIOReturnSuccess) {
            ok = false;
        }
    }

    if (!ok) {
        (void)rdna4dcn::dispProgramDcnVmContext15(0ull, 0ull, 0ull, 0u, 0u, false);
        write_mmhub_vmid15_regs(dev, ctx.gmc, 0ull, 0ull, false);
        gDispVm.rootReady = false;
        gDispVm.table.reset_all();
        AMDGPU_LOG("dispvm", "MMHUB VMID 15 S3 resume FAILED — disabled CONTEXT15 fail-closed");
    } else {
        AMDGPU_LOG("dispvm", "MMHUB VMID 15 S3 resume OK (rootMc=%#llx restoredSlots=%u)",
                   static_cast<unsigned long long>(rootMc), restoredSlots);
    }
    IOLockUnlock(lk);
    return ok;
}

void display_vm_teardown(bool leak) {
    IOLock *lk = __atomic_load_n(&gDispVm.lock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);

    const bool effLeak = leak || n1c_hung();
    if (gDispVm.rootReady && gCtx && gCtx->dev) {
        if (!effLeak) {
            (void)rdna4dcn::dispProgramDcnVmContext15(0ull, 0ull, 0ull, 0u, 0u, false);
            write_mmhub_vmid15_regs(*gCtx->dev, gCtx->gmc, 0ull, 0ull, false);
            (void)gmc_flush_gpu_tlb(*gCtx->dev, gCtx->gmc, gCtx->gmc.mmhub,
                                    garnetdispvm::kDisplayVmid, 0u);
        }
        for (uint32_t i = 0u; i < garnetdispvm::kMaxDisplayVmSlots; ++i) {
            if (gDispVm.slotPtb[i].size != 0ull) {
                if (!effLeak) n1c_vram_free_excl(*gCtx, gDispVm.slotPtb[i]);
                gDispVm.slotPtb[i] = VRAMAllocation {};
            }
        }
        if (gDispVm.rootPt.size != 0ull) {
            if (!effLeak) n1c_vram_free_excl(*gCtx, gDispVm.rootPt);
            gDispVm.rootPt = VRAMAllocation {};
        }
        gDispVm.rootReady = false;
    }
    gDispVm.table.reset_all();
    IOLockUnlock(lk);
}

} // namespace amdgpu
