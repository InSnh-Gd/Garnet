// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan regression suite for User-Space SDMA Transfer Rings & Cross-Queue Async DMA.

#include "sdma_user_ring.hpp"
#include "nbif_v6_3_1.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace amdgpu;
using namespace amdgpu::sdma_user;

namespace amdgpu {
void rdna4_logf(const char *, ...) {}
void smu_idle_dpm_note_activity(bool, bool) {}

static uint64_t gFakeSysmemBus = 0x200000000ull;

kern_return_t sysmem_alloc(SysMem &out, size_t size, size_t align) {
    (void)align;
    void *p = std::calloc(1, size);
    if (!p) return kIOReturnNoMemory;
    out.cpu = p;
    out.bus = gFakeSysmemBus;
    out.size = size;
    gFakeSysmemBus += (size + 0xFFFull) & ~0xFFFull;
    return kIOReturnSuccess;
}

void sysmem_free(SysMem &m) {
    if (m.cpu) {
        std::free(m.cpu);
        m.cpu = nullptr;
    }
    m.bus = 0;
    m.size = 0;
}

kern_return_t gmc_bind_existing(DeviceContext &dev, GMCContext &gmc, uint64_t busAddr,
                                size_t size, uint64_t *outGpuVa) {
    if (gmc.inited && gmc.gart_pt_bus != 0ull && gmc.gart_size != 0ull) {
        const uint64_t off = gmc.gart_bump_offset;
        const uint64_t aligned = (size + kAMDGPUGPUPageSize - 1ull) & ~(kAMDGPUGPUPageSize - 1ull);
        if (off + aligned > gmc.gart_size) return kIOReturnNoSpace;
        const uint64_t pteOff = gmc.gart_pt_vram_offset + (off / kAMDGPUGPUPageSize) * 8ull;
        const uint64_t pte = (busAddr & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(dev, pteOff, pte);
        gmc.gart_bump_offset += aligned;
        if (outGpuVa) *outGpuVa = gmc.gart_start + off;
        return kIOReturnSuccess;
    }
    if (outGpuVa) *outGpuVa = busAddr;
    return kIOReturnSuccess;
}
} // namespace amdgpu

static int gChecks = 0;
static int gFailures = 0;

static void check(bool cond, const char *desc) {
    ++gChecks;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", desc);
        ++gFailures;
    }
}

struct TestRig {
    static constexpr uint32_t kBar0Bytes = 2u * 1024u * 1024u;
    static constexpr uint32_t kBar2Bytes = 16u * 1024u;
    static constexpr uint32_t kFlushReg  = 0x0FE0u;

    std::vector<uint32_t> regs;
    std::vector<uint8_t> bar0;
    std::vector<uint8_t> bar2;
    DeviceContext dev {};
    GMCContext gmc {};
    SDMAContext sdma {};
    uint32_t fakeWb[kSDMAWBPageBytes / 4u] {};

    void setup(uint8_t gcMaj, uint8_t gcMin, uint8_t gcRev, uint32_t numEngines) {
        regs.assign(0x10000u, 0u);
        bar0.assign(kBar0Bytes, 0u);
        bar2.assign(kBar2Bytes, 0u);
        dev = DeviceContext{};
        sdma = SDMAContext{};

        dev.rmmio = regs.data();
        dev.rmmioSize = regs.size() * sizeof(uint32_t);
        dev.bar0 = bar0.data();
        dev.bar0Size = bar0.size();
        dev.bar2 = bar2.data();
        dev.bar2Size = bar2.size();
        dev.vramSizeBytes = kBar0Bytes;
        dev.vramLimit = kBar0Bytes;
        dev.vramMcBase = 0x8000000000ull;

        dev.ip.version[static_cast<int>(IPBlock::GC)] = { gcMaj, gcMin, gcRev };
        dev.ip.version[static_cast<int>(IPBlock::NBIO)] = { 6u, 3u, 1u };
        dev.ip.setBase(IPBlock::GC, 0, 0x1000u);
        dev.ip.setBase(IPBlock::GC, 1, 0x2000u);
        dev.ip.setBase(IPBlock::NBIO, 2, 0x100u);
        if (numEngines >= 2u) {
            dev.ip.setBase(IPBlock::SDMA1, 0, 0x1600u);
        }
        regs[0x100u + NBIORegs::BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL] = kFlushReg * 4u;

        // soc24 doorbell map matching amdgpu_doorbell.cpp.
        dev.doorbell.index.sdma_engine[0] = 0x100u;
        dev.doorbell.index.sdma_engine[1] = 0x10Au;
        dev.doorbell.index.sdma_doorbell_range = 20u;

        gmc.vram_start = dev.vramMcBase;
        gmc.vram_alloc.init(dev.vramMcBase, kBar0Bytes);

        for (uint32_t i = 0u; i < kSDMAInstanceCount; ++i) {
            sdma.instance_present[i] = (i < numEngines);
            sdma.instance[i].instance = i;
            sdma.instance[i].inited = (i < numEngines);
            sdma.instance[i].enabled = (i < numEngines);
            sdma.instance[i].wb_cpu = fakeWb;
            sdma.instance[i].doorbell_index = dev.doorbell.index.sdma_engine[i] << 1;
        }
    }

    uint32_t qreg(uint32_t instance, uint32_t queue, uint32_t reg) const {
        return sdma_reg_offset(dev, instance, reg + queue * kSDMA_QUEUE_STRIDE);
    }

    uint32_t ringDword(const SdmaSlotRuntime &rt, uint64_t dwIdx) const {
        const uint32_t slot = static_cast<uint32_t>(dwIdx & rt.ring_ptr_mask);
        uint32_t v = 0u;
        std::memcpy(&v, bar0.data() + rt.ring_vram_off + static_cast<uint64_t>(slot) * 4ull, 4u);
        return v;
    }

    uint64_t readDoorbell64(uint32_t dbDword) const {
        uint64_t v = 0ull;
        std::memcpy(&v, bar2.data() + static_cast<uint64_t>(dbDword) * 4ull, 8u);
        return v;
    }
};

static void test_multi_sku_slot_gating() {
    check(garnet_sdma_engine_count_for_sku(0x0c0000u, false) == 1u,
          "Navi 44 (GC 12.0.0) reports 1 SDMA engine");
    check(garnet_sdma_engine_count_for_sku(0x0c0001u, true) == 2u,
          "Navi 48 (GC 12.0.1) reports 2 SDMA engines");
    check(garnet_sdma_engine_count_for_sku(0x0b0000u, false) == 0u,
          "Unknown GC without SDMA1 fails closed to 0 engines");

    check(garnet_sdma_max_user_slots(0x0c0000u, 1u) == 2u,
          "Navi 44 exposes 2 extra SDMA queues (SDMA0 Q1/Q2)");
    check(garnet_sdma_max_user_slots(0x0c0001u, 2u) == 4u,
          "Navi 48 exposes 4 extra SDMA queues (SDMA0/1 Q1/Q2)");
    check(garnet_sdma_max_user_slots(0x0c0001u, 0u) == 0u,
          "Zero present SDMA engines fails closed to 0 slots");

    // Hardware manager Navi 44 (2 slots) vs Navi 48 (4 slots).
    TestRig rig44;
    rig44.setup(12u, 0u, 0u, 1u);
    SdmaUserRingManager mgr44;
    check(mgr44.init(rig44.dev, rig44.sdma) == kIOReturnSuccess, "Navi 44 manager init succeeds");
    check(mgr44.activeSlots() == 2u, "Navi 44 manager exposes exactly 2 slots");

    garnet_sdma_query_out q44{};
    check(mgr44.queryCaps(rig44.dev, &q44) == kIOReturnSuccess &&
          q44.sdma_instances == 1u && q44.num_queues == 2u && q44.sdma_ip_version == 0x070000u,
          "Navi 44 queryCaps reports 1 engine, 2 queues, SDMA 7.0.0");

    garnet_sdma_ring_alloc_in ain{};
    ain.abi = RDNA4N_ABI_VERSION;
    ain.ring_size_bytes = 16384u;
    ain.preferred_slot = GARNET_SDMA_SLOT_ANY;
    ain.flags = GARNET_SDMA_RING_F_DIRECT_USER;
    ain.ring_gpu_va = 0x40000000ull;
    ain.wb_gpu_va = 0x40080000ull;

    garnet_sdma_ring_alloc_out aout[3]{};
    check(mgr44.allocUserRing(rig44.dev, rig44.gmc, 0x101ull, 2u, ain, &aout[0]) == kIOReturnSuccess,
          "Navi 44 leases slot 0 (SDMA0 Q1)");
    check(aout[0].slot_index == 0u && aout[0].sdma_instance == 0u && aout[0].sdma_queue == 1u &&
          aout[0].doorbell_dword_index == 0x202u && aout[0].vmid == 2u &&
          aout[0].ring_gpu_va == 0x40000000ull,
          "Navi 44 slot 0 metadata matches SDMA0 Q1 db=0x202 and user-VMID ring VA");
    check(rig44.gmc.vram_alloc.bytes_used() == 0ull,
          "DIRECT_USER ring never allocates VMID-0 VRAM");
    ain.ring_gpu_va = 0x40100000ull;
    ain.wb_gpu_va = 0x40180000ull;
    check(mgr44.allocUserRing(rig44.dev, rig44.gmc, 0x101ull, 2u, ain, &aout[1]) == kIOReturnSuccess,
          "Navi 44 leases slot 1 (SDMA0 Q2)");
    check(aout[1].slot_index == 1u && aout[1].sdma_instance == 0u && aout[1].sdma_queue == 2u &&
          aout[1].doorbell_dword_index == 0x204u,
          "Navi 44 slot 1 metadata matches SDMA0 Q2 db=0x204");
    ain.ring_gpu_va = 0x40200000ull;
    ain.wb_gpu_va = 0x40280000ull;
    check(mgr44.allocUserRing(rig44.dev, rig44.gmc, 0x101ull, 2u, ain, &aout[2]) == kSdmaKrNoResources,
          "Navi 44 rejects 3rd lease with kSdmaKrNoResources");
    mgr44.shutdown(rig44.dev, rig44.gmc);

    TestRig rig48;
    rig48.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr48;
    check(mgr48.init(rig48.dev, rig48.sdma) == kIOReturnSuccess, "Navi 48 manager init succeeds");
    check(mgr48.activeSlots() == 4u, "Navi 48 manager exposes 4 slots");

    garnet_sdma_query_out q48{};
    check(mgr48.queryCaps(rig48.dev, &q48) == kIOReturnSuccess &&
          q48.sdma_instances == 2u && q48.num_queues == 4u && q48.sdma_ip_version == 0x070001u,
          "Navi 48 queryCaps reports 2 engines, 4 queues, SDMA 7.0.1");

    const uint32_t expectedDb[4] = { 0x202u, 0x204u, 0x216u, 0x218u };
    const uint32_t expectedInst[4] = { 0u, 0u, 1u, 1u };
    const uint32_t expectedQ[4] = { 1u, 2u, 1u, 2u };
    for (uint32_t s = 0u; s < 4u; ++s) {
        ain.ring_gpu_va = 0x50000000ull + static_cast<uint64_t>(s) * 0x100000ull;
        ain.wb_gpu_va   = 0x50080000ull + static_cast<uint64_t>(s) * 0x100000ull;
        garnet_sdma_ring_alloc_out out{};
        check(mgr48.allocUserRing(rig48.dev, rig48.gmc, 0x200ull + s, s + 1u, ain, &out) == kIOReturnSuccess,
              "Navi 48 leases all 4 extra slots");
        check(out.slot_index == s && out.sdma_instance == expectedInst[s] &&
              out.sdma_queue == expectedQ[s] && out.doorbell_dword_index == expectedDb[s],
              "Navi 48 slot hardware mapping matches kSDMAExtSlots[]");
        const uint64_t expectedByte = static_cast<uint64_t>(expectedDb[s]) * 4ull;
        check(out.doorbell_bar2_page_offset == (expectedByte & ~0xFFFull) &&
              out.doorbell_page_in_offset == (expectedByte & 0xFFFull) &&
              out.wb_rptr_offset == GARNET_SDMA_WB_RPTR_OFFSET &&
              out.wb_wptr_offset == GARNET_SDMA_WB_WPTR_OFFSET &&
              out.wb_fence_offset == GARNET_SDMA_WB_FENCE_OFFSET &&
              out.wb_timestamp_offset == GARNET_SDMA_WB_TIMESTAMP_OFFSET,
              "Navi 48 direct-user ring exports single-page BAR2 doorbell and WB layout");
    }
    garnet_sdma_ring_alloc_out extra{};
    check(mgr48.allocUserRing(rig48.dev, rig48.gmc, 0x299ull, 5u, ain, &extra) == kSdmaKrNoResources,
          "Navi 48 rejects 5th lease");
    mgr48.shutdown(rig48.dev, rig48.gmc);
}

static void test_privilege_vmid_session_and_bounds() {
    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "init for privilege/bounds checks");

    garnet_sdma_ring_alloc_in in{};
    in.abi = RDNA4N_ABI_VERSION;
    in.ring_size_bytes = 32768u;
    in.preferred_slot = 0u;
    in.flags = GARNET_SDMA_RING_F_DIRECT_USER;
    in.ring_gpu_va = 0x60000000ull;
    in.wb_gpu_va   = 0x60100000ull;
    garnet_sdma_ring_alloc_out out{};

    // Mutually exclusive mode flags validation.
    in.flags = 0u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "zero mode flags refused");
    in.flags = GARNET_SDMA_RING_F_DIRECT_USER | GARNET_SDMA_RING_F_KERNEL_ASYNC;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "combined DIRECT_USER | KERNEL_ASYNC flags refused");
    in.flags = GARNET_SDMA_RING_F_DIRECT_USER;

    // VMID 0 and >15 must fail closed.
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 0u, in, &out) == kSdmaKrNotPrivileged,
          "VMID 0 is refused for user SDMA ring");
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 16u, in, &out) == kSdmaKrNotPrivileged,
          "VMID 16 is refused for user SDMA ring");

    // Non-power-of-2 and out-of-range ring sizes.
    in.ring_size_bytes = 24576u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "non-power-of-2 ring size refused");
    in.ring_size_bytes = 8192u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "sub-16 KiB ring size refused");
    in.ring_size_bytes = 512u * 1024u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          ">256 KiB ring size refused");

    // DIRECT_USER requires non-zero user-VMID ring_gpu_va and 4 KiB-aligned wb_gpu_va.
    in.ring_size_bytes = 32768u;
    in.ring_gpu_va = 0ull;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "DIRECT_USER rejects ring_gpu_va == 0 (never falls back to VMID-0 VRAM)");
    in.ring_gpu_va = 0x100080ull;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "unaligned ring GPU VA refused");
    in.ring_gpu_va = 0x0000800000000000ull;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "non-canonical ring GPU VA refused");
    in.ring_gpu_va = 0x60000000ull;
    in.wb_gpu_va = 0ull;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "DIRECT_USER rejects wb_gpu_va == 0 (never binds VMID-0 GART WB)");
    in.wb_gpu_va = 0x60100100ull;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "DIRECT_USER rejects unaligned wb_gpu_va");
    in.wb_gpu_va = 0x0000800000000000ull;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, in, &out) == kIOReturnBadArgument,
          "DIRECT_USER rejects non-canonical wb_gpu_va");
    in.wb_gpu_va = 0x60100000ull;

    // KERNEL_ASYNC rejects caller-supplied user VAs (must be 0).
    garnet_sdma_ring_alloc_in kaBad = in;
    kaBad.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x111ull, 3u, kaBad, &out) == kIOReturnBadArgument,
          "KERNEL_ASYNC rejects non-zero user ring_gpu_va/wb_gpu_va");

    // Session token 0 refused.
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0ull, 3u, in, &out) == kSdmaKrNotPermitted,
          "zero session token refused");

    // Valid DIRECT_USER lease on VMID 7: verify HW registers enforce RB_PRIV=0, RB_VMID=7,
    // IB_ENABLE=1, and user-VMID ring + WB addresses (zero VMID-0 VRAM used).
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0xA11CEull, 7u, in, &out) == kIOReturnSuccess,
          "valid VMID 7 direct user ring succeeds");
    const SDMARegOffsets &t = sdma_regs(rig.dev);
    const uint32_t rbCntl = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_CNTL)];
    const uint32_t ibCntl = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_IB_CNTL)];
    const uint32_t dbReg  = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_DOORBELL)];
    const uint32_t dbOff  = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_DOORBELL_OFFSET)];
    const uint32_t rbBase = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_BASE)];
    const uint32_t rptrLo = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_RPTR_ADDR_LO)];
    const uint32_t rptrHi = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_RPTR_ADDR_HI)];
    const uint32_t wptrLo = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_WPTR_POLL_ADDR_LO)];
    const uint32_t wptrHi = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_WPTR_POLL_ADDR_HI)];
    check(REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV) == 0u,
          "DIRECT_USER SDMA queue enforces RB_PRIV=0");
    check(REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_VMID) == 7u,
          "DIRECT_USER SDMA queue programs RB_VMID=7");
    check(rbBase == static_cast<uint32_t>(0x60000000ull >> 8) &&
          rptrLo == static_cast<uint32_t>(0x60100000ull + GARNET_SDMA_WB_RPTR_OFFSET) &&
          rptrHi == 0u &&
          wptrLo == static_cast<uint32_t>(0x60100000ull + GARNET_SDMA_WB_WPTR_OFFSET) &&
          wptrHi == 0u,
          "DIRECT_USER SDMA queue programs user-VMID RB_BASE, RPTR_ADDR, and WPTR_POLL_ADDR");
    check(rig.gmc.vram_alloc.bytes_used() == 0ull,
          "DIRECT_USER lease consumes 0 bytes of VMID-0 VRAM");
    check(REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE) == 1u &&
          REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RPTR_WRITEBACK_ENABLE) == 1u &&
          REG_GET_FIELD(rbCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, MCU_WPTR_POLL_ENABLE) == 1u,
          "user SDMA queue enables RB, RPTR writeback, and MCU WPTR poll");
    check(REG_GET_FIELD(ibCntl, SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE) == 1u,
          "user SDMA queue sets IB_ENABLE=1");
    check(REG_GET_FIELD(dbReg, SDMA0_SDMA_QUEUE0_DOORBELL, ENABLE) == 1u &&
          REG_GET_FIELD(dbOff, SDMA0_SDMA_QUEUE0_DOORBELL_OFFSET, OFFSET) == 0x202u,
          "user SDMA queue programs BAR2 doorbell 0x202");

    // Foreign session cannot free slot 0.
    check(mgr.freeUserRing(rig.dev, rig.gmc, 0xB0Bull, 0u) == kSdmaKrNotPermitted,
          "foreign session cannot release another session's ring");
    check(mgr.poolState().slots[0].leased, "slot 0 remains leased after foreign free attempt");

    // Second session leases slot 1 as KERNEL_ASYNC on VMID 8: verify HW runs RB_PRIV=1, RB_VMID=0!
    garnet_sdma_ring_alloc_in kaIn{};
    kaIn.abi = RDNA4N_ABI_VERSION;
    kaIn.ring_size_bytes = 32768u;
    kaIn.preferred_slot = 1u;
    kaIn.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out outB{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0xB0Bull, 8u, kaIn, &outB) == kIOReturnSuccess,
          "session B leases KERNEL_ASYNC slot 1");
    const uint32_t kaCntl = rig.regs[rig.qreg(0u, 2u, t.QUEUE0_RB_CNTL)];
    check(REG_GET_FIELD(kaCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV) == 1u &&
          REG_GET_FIELD(kaCntl, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_VMID) == 0u &&
          rig.gmc.vram_alloc.bytes_used() >= 32768ull,
          "KERNEL_ASYNC queue programs RB_PRIV=1, RB_VMID=0 for VMID-0 ring/WB/fence targets");
    mgr.releaseSession(rig.dev, rig.gmc, 0xA11CEull);
    check(!mgr.poolState().slots[0].leased && mgr.poolState().slots[1].leased,
          "per-session teardown releases only owning session's slots");
    check(rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_CNTL)] == 0u &&
          rig.regs[rig.qreg(0u, 1u, t.QUEUE0_DOORBELL)] == 0u,
          "released slot disables RB_CNTL and DOORBELL in HW");

    // Out-of-range BAR2 doorbell rejected fail-closed.
    rig.dev.bar2Size = 0x800u; // Below 0x202 * 4 = 0x808
    check(!sdma_ext_doorbell_in_nbif_range(rig.dev, 0x202u),
          "doorbell beyond BAR2 size rejected");
    rig.dev.bar2Size = TestRig::kBar2Bytes;
    check(!sdma_ext_doorbell_in_nbif_range(rig.dev, 0x200u),
          "Queue 0 doorbell 0x200 rejected for ext-queue use");
    check(!sdma_ext_doorbell_in_nbif_range(rig.dev, 0x203u),
          "odd (non-64-bit) doorbell index rejected");
    check(!sdma_ext_doorbell_in_nbif_range(rig.dev, 0x300u),
          "doorbell outside NBIF SDMA window rejected");

    mgr.shutdown(rig.dev, rig.gmc);
}

static void test_cross_queue_poll_regmem_wraparound_and_cycles() {
    // Verify 8-DW tail alignment NOP math for every starting phase 0..7.
    for (uint64_t w = 0ull; w < 8ull; ++w) {
        const uint32_t pad = garnet_sdma_ib_align_nops(w);
        check(pad < 8u && ((w + pad + GARNET_SDMA_PKT_INDIRECT_DW) & 7ull) == 0ull,
              "garnet_sdma_ib_align_nops aligns 6-DW INDIRECT tail to 8-DW boundary");
    }

    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "init for cross-queue async submit");

    CrossQueueFenceMap fmap{};
    fmap.fence_gpu_addr[GARNET_RING_KIND_GFX]     = 0xF0001080ull;
    fmap.fence_gpu_addr[GARNET_RING_KIND_COMPUTE] = 0xF0002080ull;
    fmap.fence_gpu_addr[GARNET_RING_KIND_VCN]     = 0xF0003080ull;
    fmap.fence_gpu_addr[GARNET_RING_KIND_SDMA]    = 0xF0004080ull;
    fmap.emitted_by_ring[GARNET_RING_KIND_GFX]     = 10ull;
    fmap.retired_by_ring[GARNET_RING_KIND_GFX]     = 5ull;
    fmap.emitted_by_ring[GARNET_RING_KIND_COMPUTE] = 20ull;
    fmap.retired_by_ring[GARNET_RING_KIND_COMPUTE] = 12ull;
    fmap.emitted_by_ring[GARNET_RING_KIND_VCN]     = 4ull;
    fmap.retired_by_ring[GARNET_RING_KIND_VCN]     = 4ull; // Already retired!
    fmap.user_fence_gpu_va                         = 0x30001000ull;

    rdna4n_cs_ib ib{};
    ib.va_start = 0x1000000ull;
    ib.ib_bytes = 64u; // 16 dwords
    ib.ip_type = GARNET_HW_IP_SDMA;

    garnet_sdma_submit_in req{};
    req.abi = RDNA4N_ABI_VERSION;
    req.ctx_id = 3u;
    req.slot_index = GARNET_SDMA_SLOT_ANY;
    req.num_ibs = 1u;
    req.num_waits = 3u;
    req.flags = GARNET_SDMA_SUBMIT_F_GCR_SYNC | GARNET_SDMA_SUBMIT_F_HAS_FENCE;
    req.wait_seqnos[0] = 9ull;                              // GFX seq 9 (pending > 5)
    req.wait_seqnos[1] = 18ull | RDNA4N_SEQ_RING_COMPUTE;   // Compute seq 18 (pending > 12)
    req.wait_seqnos[2] = 4ull | RDNA4N_SEQ_RING_VCN;        // VCN seq 4 (retired <= 4 -> skipped!)

    // Fail-closed: missing fence_gpu_addr for a pending dep must return kIOReturnNotReady
    // without writing ring dwords or kicking the doorbell.
    CrossQueueFenceMap missingAddrMap = fmap;
    missingAddrMap.fence_gpu_addr[GARNET_RING_KIND_GFX] = 0ull;
    garnet_sdma_submit_out sout{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, req, &ib, missingAddrMap, &sout) == kIOReturnNotReady,
          "pending dep with fence_gpu_addr == 0 fails closed with kIOReturnNotReady");
    check(mgr.poolState().slots[0].wptr_dw == 0ull && rig.readDoorbell64(0x202u) == 0ull,
          "missing fence_gpu_addr rejection leaves ring WPTR and doorbell untouched");

    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, req, &ib, fmap, &sout) == kIOReturnSuccess,
          "cross-queue async SDMA IB submit succeeds");
    check(sout.seqno == (GARNET_SEQ_RING_SDMA | 1ull),
          "emitted seqno is tagged with GARNET_SEQ_RING_SDMA (bit 60)");
    check((sout.flags & GARNET_SDMA_SUBMIT_OUT_GPU_WAIT) != 0u &&
          mgr.slotRuntime(sout.slot_index).last_poll_regmem_count == 2u,
          "emitted exactly 2 GPU-side SDMA_OP_POLL_REGMEM waits (skipped retired VCN dep)");

    // Inspect exact dwords staged into ring VRAM:
    //   [0..5]   POLL_REGMEM (GFX fence addr, ref=9)
    //   [6..11]  POLL_REGMEM (Compute fence addr, ref=18)
    //   [12..16] GCR_REQ (vmid=4) -> wptr=17
    //   [17]     NOP alignment pad so INDIRECT tail lands on 8-DW boundary (24)
    //   [18..23] INDIRECT (va=0x1000000, exact ib_dwords=16, vmid=4)
    //   [24..27] FENCE (user fence 0x30001000, val=1)
    //   [28..31] FENCE (kernel WB fence, val=1)
    //   [32..33] TRAP
    const SdmaSlotRuntime &rt = mgr.slotRuntime(sout.slot_index);
    const uint32_t expectPollHdr = GARNET_SDMA_OP_POLL_REGMEM | (5u << 28) | (1u << 31);
    check(rig.ringDword(rt, 0) == expectPollHdr &&
          rig.ringDword(rt, 1) == 0xF0001080u &&
          rig.ringDword(rt, 2) == 0u &&
          rig.ringDword(rt, 3) == 9u &&
          rig.ringDword(rt, 4) == 0xFFFFFFFFu,
          "GFX->SDMA SDMA_OP_POLL_REGMEM packet matches GFX fence address and ref=9");
    check(rig.ringDword(rt, 6) == expectPollHdr &&
          rig.ringDword(rt, 7) == 0xF0002080u &&
          rig.ringDword(rt, 9) == 18u,
          "Compute->SDMA SDMA_OP_POLL_REGMEM packet matches Compute fence address and ref=18");
    check(rig.ringDword(rt, 12) == GARNET_SDMA_OP_GCR_REQ &&
          rig.ringDword(rt, 14) == 0xC3A10000u &&
          rig.ringDword(rt, 16) == (4u << 24),
          "SDMA_OP_GCR_REQ emitted with user VMID=4");
    check(rig.ringDword(rt, 17) == GARNET_SDMA_OP_NOP,
          "1 alignment NOP emitted before SDMA_OP_INDIRECT to align tail to 8-DW boundary (dw 24)");
    check(rig.ringDword(rt, 18) == (GARNET_SDMA_OP_INDIRECT | (4u << 16)) &&
          rig.ringDword(rt, 19) == 0x01000000u &&
          rig.ringDword(rt, 21) == 16u,
          "SDMA_OP_INDIRECT emitted with IB VA, exact ib_dwords=16, and VMID=4");
    check(rig.ringDword(rt, 24) == (GARNET_SDMA_OP_FENCE | (3u << 16)) &&
          rig.ringDword(rt, 25) == 0x30001000u &&
          rig.ringDword(rt, 27) == 1u,
          "user SDMA_OP_FENCE emitted before kernel seqno");
    check(rig.ringDword(rt, 28) == (GARNET_SDMA_OP_FENCE | (3u << 16)) &&
          rig.ringDword(rt, 31) == 1u,
          "kernel seqno SDMA_OP_FENCE emitted with value 1");
    check(rig.ringDword(rt, 32) == GARNET_SDMA_OP_TRAP &&
          rig.ringDword(rt, 33) == 3u,
          "SDMA_OP_TRAP emitted at batch tail");
    check(sout.wptr_bytes == 34ull * 4ull && rig.readDoorbell64(0x202u) == 34ull * 4ull,
          "BAR2 doorbell 0x202 kicked with exact 64-bit WPTR byte offset");

    // WaitSeq before fence retires reports busy; once WB fence updates to 1, waitSeq retires!
    bool busy = false;
    uint64_t retired = 0ull, emitted = 0ull;
    check(mgr.waitSeq(rig.dev, sout.seqno, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          busy && retired == GARNET_SEQ_RING_SDMA && emitted == (GARNET_SEQ_RING_SDMA | 1ull),
          "waitSeq reports busy while SDMA WB fence is still 0");
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(rt.wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) = 1u;
    check(mgr.waitSeq(rig.dev, sout.seqno, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          !busy && retired == (GARNET_SEQ_RING_SDMA | 1ull),
          "waitSeq retires once SDMA WB fence reaches seqno 1 (SDMA->GFX visibility)");

    // Multi-slot out-of-order retirement + cross-slot SDMA->SDMA POLL_REGMEM test.
    garnet_sdma_ring_alloc_in kaSlot1{};
    kaSlot1.abi = RDNA4N_ABI_VERSION;
    kaSlot1.ring_size_bytes = 16384u;
    kaSlot1.preferred_slot = 1u;
    kaSlot1.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out kaSlot1Out{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x555ull, 4u, kaSlot1, &kaSlot1Out) == kIOReturnSuccess &&
          kaSlot1Out.slot_index == 1u,
          "lease second KERNEL_ASYNC slot 1 for OOO multi-slot test");

    garnet_sdma_submit_in s0Req{};
    s0Req.abi = RDNA4N_ABI_VERSION;
    s0Req.ctx_id = 3u;
    s0Req.slot_index = 0u;
    s0Req.num_ibs = 1u;
    garnet_sdma_submit_out s0Out{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, s0Req, &ib, fmap, &s0Out) == kIOReturnSuccess &&
          s0Out.seqno == (GARNET_SEQ_RING_SDMA | 2ull),
          "Slot 0 submits SDMA seq #2 (remains in-flight)");

    // Slot 1 submits seq #3 waiting on Slot 0's seq #2 -> verifies GPU POLL_REGMEM targets Slot 0 WB fence!
    garnet_sdma_submit_in s1WaitReq{};
    s1WaitReq.abi = RDNA4N_ABI_VERSION;
    s1WaitReq.ctx_id = 3u;
    s1WaitReq.slot_index = 1u;
    s1WaitReq.num_ibs = 1u;
    s1WaitReq.num_waits = 1u;
    s1WaitReq.wait_seqnos[0] = GARNET_SEQ_RING_SDMA | 2ull;
    garnet_sdma_submit_out s1Out3{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, s1WaitReq, &ib, fmap, &s1Out3) == kIOReturnSuccess &&
          s1Out3.seqno == (GARNET_SEQ_RING_SDMA | 3ull),
          "Slot 1 submits SDMA seq #3 with cross-slot wait on Slot 0 seq #2");
    const SdmaSlotRuntime &rt1 = mgr.slotRuntime(1u);
    const uint64_t expectSlot0FenceAddr = rt.wb_bus + GARNET_SDMA_WB_FENCE_OFFSET;
    check((s1Out3.flags & GARNET_SDMA_SUBMIT_OUT_GPU_WAIT) != 0u &&
          rig.ringDword(rt1, 0) == expectPollHdr &&
          rig.ringDword(rt1, 1) == static_cast<uint32_t>(expectSlot0FenceAddr & 0xFFFFFFFFull) &&
          rig.ringDword(rt1, 2) == static_cast<uint32_t>(expectSlot0FenceAddr >> 32) &&
          rig.ringDword(rt1, 3) == 2u,
          "cross-slot SDMA->SDMA wait emits POLL_REGMEM targeting Slot 0's exact WB fence address");

    // Slot 1 submits independent seq #4, then retires Slot 1 to 4 while Slot 0 stays at 1!
    garnet_sdma_submit_in s1IndepReq{};
    s1IndepReq.abi = RDNA4N_ABI_VERSION;
    s1IndepReq.ctx_id = 3u;
    s1IndepReq.slot_index = 1u;
    s1IndepReq.num_ibs = 1u;
    garnet_sdma_submit_out s1Out4{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, s1IndepReq, &ib, fmap, &s1Out4) == kIOReturnSuccess &&
          s1Out4.seqno == (GARNET_SEQ_RING_SDMA | 4ull),
          "Slot 1 submits SDMA seq #4");
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(rt1.wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) = 4u;

    check(mgr.waitSeq(rig.dev, GARNET_SEQ_RING_SDMA | 2ull, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          busy && retired == (GARNET_SEQ_RING_SDMA | 1ull),
          "OOO Slot 1 retirement (#4) never falsely retires older in-flight Slot 0 seq #2");
    check(mgr.waitSeq(rig.dev, GARNET_SEQ_RING_SDMA | 4ull, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          !busy && retired == (GARNET_SEQ_RING_SDMA | 1ull),
          "waitSeq on completed Slot 1 seq #4 returns !busy while contiguous retired stays at #1");

    // Now retire Slot 0 to #2 -> contiguous global retired jumps all the way to #4!
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(rt.wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) = 2u;
    check(mgr.waitSeq(rig.dev, GARNET_SEQ_RING_SDMA | 2ull, 0u, &busy, &retired, &emitted) == kIOReturnSuccess &&
          !busy && retired == (GARNET_SEQ_RING_SDMA | 4ull),
          "retiring Slot 0 seq #2 advances contiguous global retired to #4");

    // Cycle / self-wait and malformed dependency rejections.
    garnet_sdma_submit_in badReq = req;
    badReq.num_waits = 1u;
    badReq.wait_seqnos[0] = GARNET_SEQ_RING_SDMA | 5ull; // Next unemitted SDMA seqno -> self-wait cycle!
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "self-wait on unemitted SDMA seqno (cycle) rejected");

    badReq.wait_seqnos[0] = 99ull; // Future unemitted GFX seqno (> 10)
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "wait on future unemitted GFX seqno rejected");

    badReq.wait_seqnos[0] = RDNA4N_SEQ_RING_COMPUTE | GARNET_SEQ_RING_SDMA | 1ull; // Multi-tag invalid
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "multi-ring tagged seqno rejected");

    badReq.wait_seqnos[0] = (1ull << 63) | 1ull; // Bit 63 invalid
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "bit-63 seqno rejected");

    badReq.num_waits = GARNET_SDMA_MAX_WAIT_DEPS + 1u;
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, badReq, &ib, fmap, &sout) == kIOReturnBadArgument,
          "wait dep count > 8 rejected");

    // WPTR wraparound & full-ring backpressure test (4096-dword ring).
    garnet_sdma_submit_in simpleReq{};
    simpleReq.abi = RDNA4N_ABI_VERSION;
    simpleReq.ctx_id = 3u;
    simpleReq.slot_index = 0u;
    simpleReq.num_ibs = 1u;
    uint32_t okSubmits = 0u;
    bool hitBackpressure = false;
    for (uint32_t iter = 0u; iter < 500u; ++iter) {
        const kern_return_t r = mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u,
                                                  simpleReq, &ib, fmap, &sout);
        if (r == kIOReturnNoSpace) {
            hitBackpressure = true;
            break;
        }
        if (r == kIOReturnSuccess) ++okSubmits;
    }
    check(hitBackpressure && okSubmits > 200u,
          "full-ring backpressure returns kIOReturnNoSpace before overwriting unread packets");

    // Advance RPTR and retire fence in writeback to trigger wraparound past 4096 dwords!
    const uint64_t prevWptrDw = mgr.poolState().slots[0].wptr_dw;
    *reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(rt.wb_cpu) + GARNET_SDMA_WB_RPTR_OFFSET) = prevWptrDw * 4ull;
    *reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(rt.wb_cpu) + GARNET_SDMA_WB_FENCE_OFFSET) =
        static_cast<uint32_t>(mgr.poolState().slots[0].emitted_seq);
    bool wrapOk = true;
    for (uint32_t k = 0u; k < 5u; ++k) {
        if (mgr.submitAsyncIb(rig.dev, rig.gmc, 0x555ull, 4u, simpleReq, &ib, fmap, &sout) != kIOReturnSuccess) {
            wrapOk = false;
            break;
        }
    }
    check(wrapOk,
          "advancing RPTR restores ring space and wraps WPTR past ring size cleanly");
    check(mgr.poolState().slots[0].wptr_dw > rt.ring_size_dwords,
          "WPTR wrapped past 4096 dwords monotonically");

    // Pure corrupt rptr > wptr check.
    check(garnet_sdma_ring_free_dwords(100ull, 200ull, 4096u, 32u) == 0u,
          "corrupt rptr > wptr fails closed with 0 free dwords");

    mgr.shutdown(rig.dev, rig.gmc);
}

static void test_s3_quiesce_resume_and_hang_quarantine() {
    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);
    SdmaUserRingManager mgr;
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "init for S3 + hang tests");

    garnet_sdma_ring_alloc_in in{};
    in.abi = RDNA4N_ABI_VERSION;
    in.ring_size_bytes = 16384u;
    in.preferred_slot = 0u;
    in.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;
    garnet_sdma_ring_alloc_out out{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x777ull, 5u, in, &out) == kIOReturnSuccess,
          "lease kernel-async slot 0 before S3");

    garnet_sdma_ring_alloc_in duIn{};
    duIn.abi = RDNA4N_ABI_VERSION;
    duIn.ring_size_bytes = 16384u;
    duIn.preferred_slot = 1u;
    duIn.flags = GARNET_SDMA_RING_F_DIRECT_USER;
    duIn.ring_gpu_va = 0x70000000ull;
    duIn.wb_gpu_va   = 0x70100000ull;
    garnet_sdma_ring_alloc_out duOut{};
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x777ull, 6u, duIn, &duOut) == kIOReturnSuccess,
          "lease direct-user slot 1 before S3");

    // S3 Dekker quiesce & drain.
    check(mgr.s3QuiesceAndDrain(rig.dev, 50000u) == kIOReturnSuccess && mgr.isS3Quiesced(),
          "S3 quiesce & drain succeeds when RPTR == WPTR");
    const SDMARegOffsets &t = sdma_regs(rig.dev);
    check(rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_CNTL)] == 0u &&
          rig.regs[rig.qreg(0u, 1u, t.QUEUE0_IB_CNTL)] == 0u &&
          rig.regs[rig.qreg(0u, 1u, t.QUEUE0_DOORBELL)] == 0u &&
          rig.regs[rig.qreg(0u, 2u, t.QUEUE0_RB_CNTL)] == 0u,
          "S3 quiesce clears RB_CNTL, IB_CNTL, and DOORBELL on all active slots");

    // Submissions and allocations refused while S3-quiesced.
    rdna4n_cs_ib ib{};
    ib.va_start = 0x2000000ull;
    ib.ib_bytes = 32u;
    ib.ip_type = GARNET_HW_IP_SDMA;
    garnet_sdma_submit_in sreq{};
    sreq.abi = RDNA4N_ABI_VERSION;
    sreq.slot_index = 0u;
    sreq.num_ibs = 1u;
    garnet_sdma_submit_out sout{};
    CrossQueueFenceMap fmap{};
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x777ull, 5u, sreq, &ib, fmap, &sout) == kIOReturnNotReady,
          "async submit refused while S3-quiesced");

    garnet_sdma_ring_alloc_out out2{};
    in.preferred_slot = 2u;
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x777ull, 5u, in, &out2) == kIOReturnNotReady,
          "ring alloc refused while S3-quiesced");

    // S3 resume re-programs NBIF + ext-queue hardware:
    //   Slot 0 (KERNEL_ASYNC): RB_PRIV=1, RB_VMID=0, IB_ENABLE=1
    //   Slot 1 (DIRECT_USER):  RB_PRIV=0, RB_VMID=6, IB_ENABLE=1
    check(mgr.s3ResumeReprogram(rig.dev) == kIOReturnSuccess && !mgr.isS3Quiesced(),
          "S3 resume re-programs active SDMA ext-queues and clears quiesce");
    const uint32_t resumedCntl0 = rig.regs[rig.qreg(0u, 1u, t.QUEUE0_RB_CNTL)];
    const uint32_t resumedCntl1 = rig.regs[rig.qreg(0u, 2u, t.QUEUE0_RB_CNTL)];
    check(REG_GET_FIELD(resumedCntl0, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE) == 1u &&
          REG_GET_FIELD(resumedCntl0, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV) == 1u &&
          REG_GET_FIELD(resumedCntl0, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_VMID) == 0u &&
          REG_GET_FIELD(rig.regs[rig.qreg(0u, 1u, t.QUEUE0_IB_CNTL)],
                        SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE) == 1u,
          "S3 resume restores KERNEL_ASYNC slot 0 with RB_ENABLE=1, RB_PRIV=1, RB_VMID=0, IB_ENABLE=1");
    check(REG_GET_FIELD(resumedCntl1, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_ENABLE) == 1u &&
          REG_GET_FIELD(resumedCntl1, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_PRIV) == 0u &&
          REG_GET_FIELD(resumedCntl1, SDMA0_SDMA_QUEUE0_RB_CNTL, RB_VMID) == 6u &&
          REG_GET_FIELD(rig.regs[rig.qreg(0u, 2u, t.QUEUE0_IB_CNTL)],
                        SDMA0_SDMA_QUEUE0_IB_CNTL, IB_ENABLE) == 1u,
          "S3 resume restores DIRECT_USER slot 1 with RB_ENABLE=1, RB_PRIV=0, RB_VMID=6, IB_ENABLE=1");
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x777ull, 5u, sreq, &ib, fmap, &sout) == kIOReturnSuccess,
          "async submit resumes cleanly after S3 resume");

    // GPU-hang quarantine: latches permanently, refuses alloc/submit/wait, retains DMA VRAM backing.
    const uint64_t vramUsedBeforeHang = rig.gmc.vram_alloc.bytes_used();
    mgr.quarantineOnHang(rig.dev);
    check(mgr.isQuarantined() && mgr.activeSlots() == 0u,
          "quarantineOnHang latches quarantined and hides active slots");
    check(mgr.submitAsyncIb(rig.dev, rig.gmc, 0x777ull, 5u, sreq, &ib, fmap, &sout) == kSdmaKrAborted,
          "quarantined manager rejects async submit with kSdmaKrAborted");
    check(mgr.allocUserRing(rig.dev, rig.gmc, 0x777ull, 5u, in, &out2) == kSdmaKrAborted,
          "quarantined manager rejects ring alloc with kSdmaKrAborted");
    bool busy = false;
    check(mgr.waitSeq(rig.dev, sout.seqno, 0u, &busy, nullptr, nullptr) == kSdmaKrAborted,
          "quarantined manager returns kSdmaKrAborted from waitSeq");
    check(mgr.s3ResumeReprogram(rig.dev) == kSdmaKrAborted,
          "quarantined manager refuses S3 resume re-arming");

    // Retain DMA backing on teardown when quarantined (prevent DMA-after-free).
    mgr.releaseSession(rig.dev, rig.gmc, 0x777ull);
    check(rig.gmc.vram_alloc.bytes_used() == vramUsedBeforeHang,
          "quarantined teardown retains ring VRAM allocation to prevent DMA-after-free");

    // Free test-allocated SysMem cleanly for ASan leak checker (only ring VRAM is retained in mock allocator).
    for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
        if (mgr.slotRuntime(i).wb_cpu != nullptr) {
            std::free(mgr.slotRuntime(i).wb_cpu);
        }
    }
    mgr.shutdown(rig.dev, rig.gmc);
}

static void test_fixed_gart_slot_reuse_and_dummy_unbind() {
    TestRig rig;
    rig.setup(12u, 0u, 1u, 2u);

    // Enable inited GART table with dummy page in BAR0 so SdmaUserRingManager reserves a fixed
    // 4 KiB GART slot once per SDMA slot, reuses it without leaking gart_bump_offset,
    // overwrites the PTE with dummy_page_bus on free, and invokes flush_vmid0().
    rig.gmc.inited = true;
    rig.gmc.gart_start = 0x10000000ull;
    rig.gmc.gart_size = 64u * kAMDGPUGPUPageSize;
    rig.gmc.gart_bump_offset = 4u * kAMDGPUGPUPageSize;
    rig.gmc.gart_pt_vram_offset = 0x180000ull; // inside 2 MiB bar0
    rig.gmc.gart_pt_bus = rig.dev.vramMcBase + rig.gmc.gart_pt_vram_offset;
    rig.gmc.dummy_page_bus = 0xDEADBEEF000ull;

    static uint32_t gFlushCount = 0u;
    gFlushCount = 0u;

    SdmaUserRingManager mgr;
    SdmaVramLockHooks hooks{};
    hooks.flush_vmid0 = [](void *) { ++gFlushCount; };
    mgr.setVramLockHooks(hooks);
    check(mgr.init(rig.dev, rig.sdma) == kIOReturnSuccess, "fixed-GART slot manager init succeeds");

    garnet_sdma_ring_alloc_in in{};
    in.abi = RDNA4N_ABI_VERSION;
    in.ring_size_bytes = 16384u;
    in.preferred_slot = 0u;
    in.flags = GARNET_SDMA_RING_F_KERNEL_ASYNC;

    uint64_t bumpAfterFirst = 0ull;
    uint64_t firstWbVa = 0ull;
    auto readPte = [&](uint64_t va) -> uint64_t {
        const uint64_t pteOff = rig.gmc.gart_pt_vram_offset +
                                ((va - rig.gmc.gart_start) / kAMDGPUGPUPageSize) * 8ull;
        uint64_t v = 0ull;
        std::memcpy(&v, rig.bar0.data() + pteOff, sizeof(v));
        return v;
    };

    for (uint32_t iter = 0u; iter < 5u; ++iter) {
        garnet_sdma_ring_alloc_out out{};
        check(mgr.allocUserRing(rig.dev, rig.gmc, 0x900ull + iter, 3u, in, &out) == kIOReturnSuccess,
              "KERNEL_ASYNC ring alloc succeeds across reuse cycles");
        if (iter == 0u) {
            bumpAfterFirst = rig.gmc.gart_bump_offset;
            firstWbVa = mgr.slotRuntime(0u).wb_bus;
            check(bumpAfterFirst == 5u * kAMDGPUGPUPageSize,
                  "first KERNEL_ASYNC alloc reserves one fixed 4 KiB GART slot");
        } else {
            check(rig.gmc.gart_bump_offset == bumpAfterFirst,
                  "repeated alloc/free cycles do not leak gart_bump_offset");
            check(mgr.slotRuntime(0u).wb_bus == firstWbVa,
                  "slot 0 reuses its fixed GART VA across alloc/free cycles");
        }
        constexpr uint64_t kPteAddrMask = 0x0000FFFFFFFFF000ULL;
        check((readPte(firstWbVa) & kPteAddrMask) == mgr.slotRuntime(0u).wb_mem.bus,
              "active KERNEL_ASYNC slot programs live WB bus address in GART PTE");

        const uint32_t flushesBeforeFree = gFlushCount;
        check(mgr.freeUserRing(rig.dev, rig.gmc, 0x900ull + iter, 0u) == kIOReturnSuccess,
              "KERNEL_ASYNC free succeeds");
        check((readPte(firstWbVa) & kPteAddrMask) == rig.gmc.dummy_page_bus,
              "freed KERNEL_ASYNC slot overwrites GART PTE with dummy_page_bus");
        check(gFlushCount == flushesBeforeFree + 1u,
              "freed KERNEL_ASYNC slot flushes VMID 0 TLB before freeing SysMem");
    }
    mgr.shutdown(rig.dev, rig.gmc);
}

int main() {
    test_multi_sku_slot_gating();
    test_privilege_vmid_session_and_bounds();
    test_cross_queue_poll_regmem_wraparound_and_cycles();
    test_s3_quiesce_resume_and_hang_quarantine();
    test_fixed_gart_slot_reuse_and_dummy_unbind();

    std::printf("sdma_user_ring_test: %d/%d checks passed\n", gChecks - gFailures, gChecks);
    return gFailures ? 1 : 0;
}
