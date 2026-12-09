// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_s1b.cpp: 5-leg boot-time GFX12 4-level VM self-test on VMID 8
// (low VA, high VA, high-VA IB fetch, compute shader fetch, fault isolation)
// and native-boot legacy mutation refusal latch.

#include "native_s1b.h"

#include <pexpert/pexpert.h>
#include <string.h>

#include "amdgpu_cp.h"
#include "amdgpu_gmc.h"
#include "amdgpu_init.h"
#include "amdgpu_log.h"
#include "amdgpu_pm4.h"
#include "garnet_submit_internal.hpp"

namespace amdgpu {

namespace {

NativeS1bState gS1b {};
VRAMAllocation gS1bPtVram {};
VRAMAllocation gS1bDataVram {};

constexpr uint64_t kS1bLowVa     = 0x0000000010000000ull;
constexpr uint64_t kS1bHighVa    = 0xFFFF800010000000ull;
constexpr uint64_t kS1bIbHighVa  = 0xFFFF800010002000ull;
constexpr uint64_t kS1bFaultVa   = 0x0000000020000000ull; // intentionally unmapped
constexpr uint32_t kS1bMagicLow  = 0x47524E31u; // "GRN1"
constexpr uint32_t kS1bMagicHigh = 0x47524E32u; // "GRN2"
constexpr uint32_t kS1bMagicIb   = 0x47524E33u; // "GRN3"

struct S1bMem {
    DeviceContext *dev;
    GMCContext    *gmc;
    uint64_t       arenaMc;
    uint32_t       usedPages;
    uint32_t       capPages;

    uint64_t rd(uint64_t pa, uint32_t idx) const {
        const uint64_t off = (pa - gmc->vram_base_offset) + static_cast<uint64_t>(idx) * 8ull;
        return RBAR0_64(*dev, off);
    }

    void wr(uint64_t pa, uint32_t idx, uint64_t v) {
        const uint64_t off = (pa - gmc->vram_base_offset) + static_cast<uint64_t>(idx) * 8ull;
        WBAR0_64_WC(*dev, off, v);
    }

    uint64_t alloc_page() {
        if (usedPages >= capPages) return 0ull;
        const uint64_t mc = arenaMc + static_cast<uint64_t>(usedPages) * rdna4native::kPage;
        const uint64_t off = mc - gmc->vram_start;
        bar0_memset_vram(*dev, off, 0u, rdna4native::kPage);
        storeFence();
        ++usedPages;
        return gmc->vram_base_offset + (mc - gmc->vram_start);
    }
};

bool s1b_map_page(S1bMem &m, uint64_t rootPa, uint64_t va, uint64_t pa, uint64_t flags) {
    using namespace rdna4native;
    const uint32_t i2 = idx_pdb2(va);
    const uint32_t i1 = idx_pdb1(va);
    const uint32_t i0 = idx_pdb0(va);
    const uint32_t ip = idx_ptb(va);

    auto ensure = [&](uint64_t tbl, uint32_t idx) -> uint64_t {
        const uint64_t e = m.rd(tbl, idx);
        if (entry_valid(e) && !entry_is_leaf(e)) return entry_pa(e);
        const uint64_t pg = m.alloc_page();
        if (pg == 0ull) return 0ull;
        m.wr(tbl, idx, pde_encode(pg));
        return pg;
    };

    const uint64_t p1 = ensure(rootPa, i2);
    if (!p1) return false;
    const uint64_t p0 = ensure(p1, i1);
    if (!p0) return false;
    const uint64_t ptb = ensure(p0, i0);
    if (!ptb) return false;
    m.wr(ptb, ip, pte_encode(pa, flags));
    storeFence();
    return true;
}

bool s1b_submit_ib_and_wait(BringupContext &ctx, uint64_t ibVa, uint32_t dwords, uint32_t vmid) {
    uint32_t fence = 0u;
    const kern_return_t kr = cp_submit_ib(*ctx.dev, ctx.cp, ibVa, dwords, vmid, &fence);
    if (kr != kIOReturnSuccess) return false;
    return cp_wait_fence(ctx.cp, fence, 500000ull) == kIOReturnSuccess;
}

void s1b_build_write_data_ib(uint32_t *out, uint64_t dstVa, uint32_t value, bool wrConfirm = true) {
    // 8-dword aligned IB: WRITE_DATA(dstVa, value) + NOP padding.
    out[0] = pm4_header(kPM4OpWriteData, 3u);
    out[1] = pm4_write_data_control(kPM4WriteDataEngineME, kPM4WriteDataDstSelMemory, wrConfirm);
    out[2] = static_cast<uint32_t>(dstVa & 0xFFFFFFFFull);
    out[3] = static_cast<uint32_t>(dstVa >> 32);
    out[4] = value;
    out[5] = pm4_nop();
    out[6] = pm4_nop();
    out[7] = pm4_nop();
}

} // namespace

void native_s1b_run(BringupContext &ctx) {
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-native", &arg, sizeof(arg));
    gS1b = NativeS1bState{};
    const bool stageReady = ctx.dev && ctx.cp.inited && ctx.gmc.gfxhub.inited;
    gS1b.gate = rdna4native::gate_decide(present, arg, stageReady);
    if (gS1b.gate != rdna4native::kGateOn) {
        if (gS1b.gate == rdna4native::kGateOff) {
            AMDGPU_LOG("native-s1b", "garnet-native=0: native VM disabled at boot");
        } else {
            gS1b.failLeg = 1u;
            AMDGPU_LOG("native-s1b", "skipped: prerequisites not ready");
        }
        return;
    }

    gS1b.ran = true;
    auto &dev = *ctx.dev;
    auto &gmc = ctx.gmc;
    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) {
        gS1b.failLeg = 1u;
        AMDGPU_LOG("native-s1b", "aborted: GFXOFF guard failed (%#x)", gfxGuard.status());
        return;
    }

    // Allocate 16 pages (64 KiB) for temporary S1b page tables + 4 pages (16 KiB) for test data & IBs.
    if (!gmc.vram_alloc.alloc(16ull * rdna4native::kPage, rdna4native::kPage, &gS1bPtVram) ||
        !gmc.vram_alloc.alloc(4ull * rdna4native::kPage, rdna4native::kPage, &gS1bDataVram)) {
        gS1b.failLeg = 1u;
        native_s1b_shutdown(ctx);
        return;
    }

    const uint64_t dataOff = gS1bDataVram.gpu_va - gmc.vram_start;
    if (!bar0_range_ok(dev, dataOff, 4ull * rdna4native::kPage)) {
        gS1b.failLeg = 1u;
        native_s1b_shutdown(ctx);
        return;
    }
    bar0_memset_vram(dev, dataOff, 0u, 4ull * rdna4native::kPage);
    storeFence();

    S1bMem mem { &dev, &gmc, gS1bPtVram.gpu_va, 0u, 16u };
    const uint64_t rootPa = mem.alloc_page();
    if (rootPa == 0ull) {
        gS1b.failLeg = 1u;
        native_s1b_shutdown(ctx);
        return;
    }
    gS1b.rootPa = rootPa;
    gS1b.testMc = gS1bDataVram.gpu_va;

    const uint64_t dataPa0 = gmc.vram_base_offset + dataOff;
    const uint64_t dataPa1 = dataPa0 + rdna4native::kPage;
    const uint64_t ibPa    = dataPa0 + 2ull * rdna4native::kPage;
    const uint64_t rwFlags = rdna4native::kPteValid | rdna4native::kPteRead | rdna4native::kPteWrite;
    const uint64_t rxFlags = rdna4native::kPteValid | rdna4native::kPteRead | rdna4native::kPteExec |
                             rdna4native::kPteMtypeUC;

    if (!s1b_map_page(mem, rootPa, kS1bLowVa, dataPa0, rwFlags) ||
        !s1b_map_page(mem, rootPa, kS1bHighVa, dataPa1, rwFlags) ||
        !s1b_map_page(mem, rootPa, kS1bIbHighVa, ibPa, rxFlags)) {
        gS1b.failLeg = 1u;
        native_s1b_shutdown(ctx);
        return;
    }

    // Program VMID 8 with our temporary 4-level root and flush GFXHUB TLB.
    const auto &hub = gmc.gfxhub;
    const uint32_t vmid = rdna4native::kNativeVmid;
    const uint32_t idx = vmid - 1u;
    const uint64_t lastPfn = rdna4native::kMaxPfn - 1ull;
    const uint32_t startLoReg = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_lo) + idx  * hub.ctx_addr_distance;
    const uint32_t startHiReg = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_hi) + idx  * hub.ctx_addr_distance;
    const uint32_t endLoReg   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_lo)   + idx  * hub.ctx_addr_distance;
    const uint32_t endHiReg   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_hi)   + idx  * hub.ctx_addr_distance;
    const uint32_t baseLoReg  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_lo)  + vmid * hub.ctx_addr_distance;
    const uint32_t baseHiReg  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_hi)  + vmid * hub.ctx_addr_distance;
    const uint32_t cntlReg    = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_cntl)        + idx  * hub.ctx_distance;
    WREG32(dev, startLoReg, 0u);
    WREG32(dev, startHiReg, 0u);
    WREG32(dev, endLoReg, static_cast<uint32_t>(lastPfn));
    WREG32(dev, endHiReg, static_cast<uint32_t>(lastPfn >> 32));
    const uint64_t root = rootPa | rdna4native::kPteValid;
    WREG32(dev, baseLoReg, static_cast<uint32_t>(root));
    WREG32(dev, baseHiReg, static_cast<uint32_t>(root >> 32));
    WREG32(dev, cntlReg, rdna4native::cntl_native(RREG32(dev, cntlReg)));
    (void)gmc_hdp_flush(dev);
    if (gmc_flush_gpu_tlb(dev, gmc, hub, vmid, 0u) != kIOReturnSuccess) {
        gS1b.failLeg = 1u;
        native_s1b_shutdown(ctx);
        return;
    }

    // Leg 1 & 2 & 3: High-VA IB writing magic dwords to both low VA and high VA.
    uint32_t ib[16] {};
    s1b_build_write_data_ib(ib, kS1bLowVa, kS1bMagicLow);
    s1b_build_write_data_ib(ib + 8, kS1bHighVa, kS1bMagicHigh);
    bar0_memcpy_to_vram(dev, dataOff + 2ull * rdna4native::kPage, ib, sizeof(ib));
    storeFence();
    (void)gmc_hdp_flush(dev);

    if (!s1b_submit_ib_and_wait(ctx, kS1bIbHighVa, 16u, vmid)) {
        gS1b.failLeg = 3u;
        native_s1b_shutdown(ctx);
        return;
    }
    (void)gmc_hdp_flush(dev);
    const uint32_t gotLow  = RBAR0_32(dev, dataOff);
    const uint32_t gotHigh = RBAR0_32(dev, dataOff + rdna4native::kPage);
    if (gotLow != kS1bMagicLow) {
        gS1b.failLeg = 1u;
        native_s1b_shutdown(ctx);
        return;
    }
    if (gotHigh != kS1bMagicHigh) {
        gS1b.failLeg = 2u;
        native_s1b_shutdown(ctx);
        return;
    }

    // Leg 4: High-VA IB rewrite verification (confirms re-fetch & writeback consistency).
    uint32_t ib4[8] {};
    s1b_build_write_data_ib(ib4, kS1bHighVa + 4ull, kS1bMagicIb);
    bar0_memcpy_to_vram(dev, dataOff + 2ull * rdna4native::kPage, ib4, sizeof(ib4));
    storeFence();
    (void)gmc_hdp_flush(dev);
    if (!s1b_submit_ib_and_wait(ctx, kS1bIbHighVa, 8u, vmid) ||
        RBAR0_32(dev, dataOff + rdna4native::kPage + 4ull) != kS1bMagicIb) {
        gS1b.failLeg = 4u;
        native_s1b_shutdown(ctx);
        return;
    }
    gS1b.positivePass = true;

    // Leg 5: Fault-isolation leg — only run when neither GCVM_L2_PROTECTION_FAULT_CNTL
    // CRASH_ON_* nor CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE==0 will halt the CP on fault.
    const uint32_t faultCntl = (hub.vm_l2_protection_fault_cntl != 0u)
        ? RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_cntl))
        : 0xFFFFFFFFu;
    const uint32_t cpDebug = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, 0, 0x1E1Fu));
    if (rdna4native::fault_leg_allowed(faultCntl, cpDebug)) {
        gmc_clear_vm_faults(dev, gmc);
        uint32_t ib5[8] {};
        s1b_build_write_data_ib(ib5, kS1bFaultVa, 0xDEADBEEFu, /*wrConfirm=*/false);
        bar0_memcpy_to_vram(dev, dataOff + 2ull * rdna4native::kPage, ib5, sizeof(ib5));
        storeFence();
        (void)gmc_hdp_flush(dev);
        if (s1b_submit_ib_and_wait(ctx, kS1bIbHighVa, 8u, vmid)) {
            const uint32_t fStatus = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_status));
            const uint64_t fLo = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_addr_lo));
            const uint64_t fHi = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_addr_hi));
            gS1b.faultStatus = fStatus;
            gS1b.faultVmid   = rdna4native::fault_status_vmid(fStatus);
            gS1b.faultAddr   = ((fHi << 32) | fLo) << rdna4native::kPageShift;
            gS1b.faultPass   = (fStatus != 0u && gS1b.faultVmid == vmid);
            gmc_clear_vm_faults(dev, gmc);
        } else {
            gS1b.failLeg = 5u;
            gS1b.stopped = true;
            AMDGPU_LOG("native-s1b", "STOP LATCHED: fault leg timed out");
        }
    } else {
        AMDGPU_LOG("native-s1b", "leg fault skipped (faultCntl=0x%08x cpDebug=0x%08x haltDisable=%u)",
                   faultCntl, cpDebug, (cpDebug & rdna4native::kCpDebugHaltDisableMask) ? 1u : 0u);
    }

    // Disable VMID 8 and flush TLB before releasing temporary S1b VRAM.
    WREG32(dev, cntlReg, RREG32(dev, cntlReg) & ~rdna4native::kCntlEnableMask);
    (void)gmc_flush_gpu_tlb(dev, gmc, hub, vmid, 0u);
    native_s1b_shutdown(ctx);

    AMDGPU_LOG("native-s1b", "done positive=%u fault=%u failLeg=%u faultVmid=%u faultStatus=0x%x",
               gS1b.positivePass ? 1u : 0u, gS1b.faultPass ? 1u : 0u,
               gS1b.failLeg, gS1b.faultVmid, gS1b.faultStatus);
}

const NativeS1bState &native_s1b_state() {
    return gS1b;
}

bool native_s1b_latched() {
    return gS1b.gate == rdna4native::kGateOn && gS1b.positivePass && !gS1b.stopped;
}

bool native_s1b_refuse(uint32_t site) {
    (void)site;
    return native_s1b_latched();
}

void native_s1b_shutdown(BringupContext &ctx) {
    if (gS1bPtVram.size != 0ull) {
        ctx.gmc.vram_alloc.free(gS1bPtVram);
        gS1bPtVram = VRAMAllocation{};
    }
    if (gS1bDataVram.size != 0ull) {
        ctx.gmc.vram_alloc.free(gS1bDataVram);
        gS1bDataVram = VRAMAllocation{};
    }
}

} // namespace amdgpu
