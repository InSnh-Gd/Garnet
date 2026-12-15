#include "amdgpu_ih.h"
#include "amdgpu_sdma.h"
#include "amdgpu_gmc.h"
#include "amdgpu_smu.h"
#include "nbif_v6_3_1.h"
#include "sdma_gcr.h"

#include <array>
#include <cstdio>

using namespace amdgpu;

namespace amdgpu {
void rdna4_logf(const char *, ...) {}
void sysmem_free(SysMem &) {}
void smu_idle_dpm_note_activity(bool, bool) {}
ScopedGfxOffGuard::ScopedGfxOffGuard(const DeviceContext &dev, bool active)
    : dev_(active ? &dev : nullptr), acquired_(active), status_(kIOReturnSuccess) {}
ScopedGfxOffGuard::~ScopedGfxOffGuard() {
    (void)dev_;
    (void)acquired_;
}
}

static int failures;
static int checks;

static void check(bool condition, const char *description) {
    ++checks;
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", description);
        ++failures;
    }
}

int main() {
    DeviceContext dev{};
    dev.ip.setBase(IPBlock::GC, 0, 1u);
    dev.ip.setBase(IPBlock::NBIO, 2, 0x100u);
    std::array<uint32_t, 0x10000> registers{}, untouched{};
    registers.fill(0x9a5ea51au);
    constexpr uint32_t flushRegister = 0x0fe0u;
    registers[0x100u + NBIORegs::BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL] = flushRegister * 4u;
    untouched = registers;
    std::array<uint32_t, 64> ring{};
    std::array<uint32_t, kSDMAWBPageBytes / sizeof(uint32_t)> wb{};
    alignas(uint64_t) std::array<uint8_t, 32> bar2{};
    dev.rmmio = registers.data();
    dev.rmmioSize = sizeof(registers);
    dev.bar0 = reinterpret_cast<volatile uint8_t *>(ring.data());
    dev.bar0Size = sizeof(ring);

    {
        constexpr uint32_t entry4 = 0x100 + 0x01cf;
        constexpr uint32_t entry5 = 0x100 + 0x01d0;
        dev.ip.version[static_cast<int>(IPBlock::NBIO)] = {6, 3, 1};
        auto expected = registers;
        expected[entry4] = (registers[entry4] & ~0xf1ffffbfu) | 0x40118809u;
        check(nbif_v6_3_1_vcn_doorbell_range(dev, 0, true) == kIOReturnSuccess && registers == expected,
              "VCN0 uses only entry 4 and covers 32-bit doorbells 0x310 through 0x317");
        expected[entry5] = (registers[entry5] & ~0xf1ffffbfu) | 0x70118c0fu;
        check(nbif_v6_3_1_vcn_doorbell_range(dev, 1, true) == kIOReturnSuccess && registers == expected,
              "VCN1 uses a separate entry and window");
        expected[entry4] &= ~0x01fe0000u;
        check(nbif_v6_3_1_vcn_doorbell_range(dev, 0, false) == kIOReturnSuccess && registers == expected &&
              nbif_v6_3_1_vcn_doorbell_range(dev, 2, true) != kIOReturnSuccess && registers == expected,
              "disabling VCN0 preserves other routes and an invalid instance writes nothing");
        registers = untouched;
    }

    SDMAInstance instance{};
    instance.inited = true;
    instance.enabled = true;
    instance.doorbell_index = 6;
    instance.ring_size_dwords = ring.size();
    instance.ring_ptr_mask = ring.size() - 1;
    instance.wb_cpu = wb.data();
    instance.wptr = 19;
    const uint32_t packet[] = { 0x1248u, 0xfe12u };
    constexpr unsigned wptrLo = kSDMAWBWptrOffset / sizeof(uint32_t);
    constexpr unsigned externalWptrLo = kSDMAWBExtWptrOffset / sizeof(uint32_t);

    check(sdma_ring_write(dev, instance, packet, 2) == 0 && instance.wptr == 19 && ring[19] == 0,
          "unmapped BAR2 refuses Queue0 packet staging without advancing its write pointer");
    check(sdma_kick_doorbell(dev, instance) != kIOReturnSuccess && wb[wptrLo] == 0 && registers == untouched,
          "unmapped BAR2 refuses Queue0 kick without publishing writeback or touching GC");
    check(sdma_q1_kick_doorbell_only(dev, instance, 19, 6) != kIOReturnSuccess && wb[externalWptrLo] == 0,
          "unmapped BAR2 refuses external doorbell before publishing its writeback pointer");

    dev.bar2 = bar2.data();
    dev.bar2Size = 31;
    check(sdma_kick_doorbell(dev, instance) != kIOReturnSuccess && wb[wptrLo] == 0 && registers == untouched,
          "Queue0 doorbell partially outside BAR2 does not publish a write pointer");

    dev.bar2Size = bar2.size();
    instance.doorbell_index = 5;
    check(sdma_kick_doorbell(dev, instance) != kIOReturnSuccess && wb[wptrLo] == 0 && registers == untouched,
          "Queue0 rejects unaligned 64-bit doorbell");

    instance.doorbell_index = 6;
    instance.wptr = 0x40000013ULL;
    registers = untouched;
    check(sdma_ring_write(dev, instance, packet, 2) == 2 && instance.wptr == 0x40000015ULL && ring[19] == 0x1248u,
          "operational BAR2 permits Queue0 packet staging");
    registers = untouched;
    uint64_t doorbell = 0;
    const auto rc = sdma_kick_doorbell(dev, instance);
    memcpy(&doorbell, bar2.data() + 24, sizeof(doorbell));
    untouched[flushRegister] = 0;
    check(rc == kIOReturnSuccess && wb[wptrLo] == 84 && wb[wptrLo + 1] == 1 &&
              doorbell == 0x100000054ULL && registers == untouched,
          "Queue0 kick publishes a 64-bit pointer to writeback and BAR2, with only the NBIO flush write");

    SDMAContext sdma{};
    sdma.instance_present[0] = true;
    sdma.instance[0] = instance;
    check(!sdma_doorbells_proven(dev, sdma),
          "mapped BAR2 and enabled Queue0 alone do not prove the GFXOFF path");

    sdma.instance[0].doorbell_test_passed = true;
    check(sdma_doorbells_proven(dev, sdma), "a proven SDMA0 suffices when SDMA1 is absent");
    sdma.instance_present[1] = true;
    sdma.instance[1] = instance;
    sdma.instance[1].doorbell_index = 4;
    check(!sdma_doorbells_proven(dev, sdma), "a present SDMA1 also needs its own fence proof");
    sdma.instance[1].doorbell_test_passed = true;
    check(sdma_doorbells_proven(dev, sdma), "both proven instances can use their BAR2 slots");
    dev.gfxoffPowerQuarantined = true;
    check(!sdma_doorbells_proven(dev, sdma) && sdma_ring_write(dev, instance, packet, 2) == 0 &&
          sdma_kick_doorbell(dev, instance) == kIOReturnNotReady &&
          wb[wptrLo] == 84 && registers == untouched,
          "quarantine refuses prior BAR2 proof and leaves ring, writeback, and MMIO unchanged");
    dev.gfxoffPowerQuarantined = false;
    dev.bar2Size = 31;
    check(!sdma_doorbells_proven(dev, sdma), "an old fence proof does not bypass current BAR2 bounds");

    auto &timed = sdma.instance[0];
    dev.bar2Size = bar2.size();

    // Pre-validation & savedWptr rollback on mid-batch error (zero orphaned ring packets).
    {
        auto rollbackInst = timed;
        rollbackInst.wptr = 7u;
        ring.fill(0x55555555u);
        const SDMALinearCopyOp badZeroOps[2] = {
            { 0x10000u, 0x14000u, 64u },
            { 0x18000u, 0x1C000u, 0u },
        };
        check(sdma_copy_linear_batch(dev, rollbackInst, badZeroOps, 2u, 0) == kIOReturnBadArgument &&
                  rollbackInst.wptr == 7u && ring[7] == 0x55555555u,
              "sdma_copy_linear_batch pre-validates zero byte_count before mutating ring or wptr");

        const SDMALinearCopyOp badMaxOps[2] = {
            { 0x10000u, 0x14000u, 64u },
            { 0x18000u, 0x1C000u, kSDMACopyLinearMaxBytes + 1u },
        };
        check(sdma_copy_linear_batch(dev, rollbackInst, badMaxOps, 2u, 0) == kIOReturnBadArgument &&
                  rollbackInst.wptr == 7u && ring[7] == 0x55555555u,
              "sdma_copy_linear_batch pre-validates oversize byte_count before mutating ring or wptr");

        // Force mid-chunk write failure after 8-DW COPY_LINEAR succeeds (wptr near u64>>2 cap -> GCR fails).
        const uint64_t nearCapWptr = (UINT64_MAX >> 2) - 10ull;
        rollbackInst.wptr = nearCapWptr;
        const SDMALinearCopyOp validOp[1] = {
            { 0x10000u, 0x14000u, 64u },
        };
        check(sdma_copy_linear_batch(dev, rollbackInst, validOp, 1u, 0) == kIOReturnNoSpace &&
                  rollbackInst.wptr == nearCapWptr,
              "sdma_copy_linear_batch restores savedWptr on mid-chunk ring write failure");
        ring.fill(0u);
    }

    timed.wptr = 0;
    const auto timedOut = sdma_copy_linear_test(dev, timed, 0x10000u, 0x14000u, 4, 0);
    check(timedOut == kIOReturnTimeout, "a kicked copy without a writeback fence times out");
    const uint32_t copyHdr = SDMA_PKT_HEADER_OP(SDMA_OP_COPY) |
                             SDMA_PKT_HEADER_SUB_OP(SDMA_SUBOP_COPY_LINEAR) |
                             SDMA_PKT_HEADER_CPV(1);
    const uint32_t preGcrCntl = (ring[2] >> 16) | ((ring[3] & 0x7u) << 16);
    const uint32_t postGcrCntl = (ring[15] >> 16) | ((ring[16] & 0x7u) << 16);
    check(ring[0] == RDNA4_SDMA_OP_GCR_REQ && preGcrCntl == RDNA4_SDMA_GCR_CNTL &&
              ring[5] == copyHdr && ring[6] == 3u &&
              ring[13] == RDNA4_SDMA_OP_GCR_REQ && postGcrCntl == RDNA4_SDMA_GCR_CNTL &&
              ring[21] == 0xDEC0FFEEu && timed.wptr == 22u,
          "Queue0 linear copy stages 22-DW pre-GCR_REQ+copy+post-GCR_REQ(GFX12 0x0001C181)+fence without in-ring HDP stalls");
    check(!sdma_doorbells_proven(dev, sdma) && sdma_ring_write(dev, timed, packet, 2) == 0,
          "a missing fence revokes admission and prevents reuse of the ring");

    GMCContext gmc{};
    gmc.vram_alloc.init(0x10000u, 0x10000u);
    VRAMAllocation ringStorage{};
    check(gmc.vram_alloc.alloc(kSDMARingDefaultBytes, kASPageSize, &ringStorage),
          "fixture allocates ring backing");
    timed.ring_gpu_va = ringStorage.gpu_va;
    const auto bytesBeforeRelease = gmc.vram_alloc.bytes_used();
    dev.ip.setBase(IPBlock::GC, 1, 0x200u);
    const auto status = sdma_reg_offset(dev, 0, sdma_regs(dev).STATUS_REG);
    registers[status] = 1;
    check(sdma_quiesce_for_teardown(dev, timed) == kIOReturnTimeout,
          "an idle-looking status cannot prove quiescence after an unresolved fence");
    sdma_release_storage(gmc, timed);
    check(timed.inited && gmc.vram_alloc.bytes_used() == bytesBeforeRelease,
          "teardown keeps the actual ring allocation while DMA may still be in flight");

    auto clean = instance;
    clean.ring_gpu_va = ringStorage.gpu_va;
    registers[status] = UINT32_MAX;
    check(sdma_quiesce_for_teardown(dev, clean) != kIOReturnSuccess && clean.enabled,
          "unreadable engine status does not authorize storage release");
    registers[status] = 1;
    check(sdma_quiesce_for_teardown(dev, clean) == kIOReturnSuccess && !clean.enabled,
          "healthy idle engine with confirmed disabled queue can be torn down");

    // NBIF 6.3.1 S2A entry 2 SDMA doorbell window covers every active SDMA instance
    // (both SDMA0 and SDMA1 64-bit doorbells) with zero overlap against CP, IH, or MES.
    {
        const uint32_t entry2Reg = 0x100u + regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL;
        registers[entry2Reg] = 0u;
        const DoorbellIndex &idx = dev.doorbell.index;
        const uint32_t wantOffset = sdma_nbif_doorbell_range_offset(idx);
        const uint32_t wantSize = sdma_nbif_doorbell_range_size(idx);
        const kern_return_t rangeKr = nbif_v6_3_1_sdma_doorbell_range(
            dev, 0, true, static_cast<int>(wantOffset), static_cast<int>(wantSize));
        const uint32_t raw = registers[entry2Reg];
        const uint32_t enabled = REG_GET_FIELD(raw, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                                               S2A_DOORBELL_PORT2_ENABLE);
        const uint32_t awid = REG_GET_FIELD(raw, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                                            S2A_DOORBELL_PORT2_AWID);
        const uint32_t awaddr = REG_GET_FIELD(raw, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                                              S2A_DOORBELL_PORT2_AWADDR_31_28_VALUE);
        const uint32_t progOffset = REG_GET_FIELD(raw, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                                                  S2A_DOORBELL_PORT2_RANGE_OFFSET);
        const uint32_t progSize = REG_GET_FIELD(raw, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                                                S2A_DOORBELL_PORT2_RANGE_SIZE);
        const uint32_t winStart = progOffset;
        const uint32_t winEnd = progOffset + progSize;
        check(rangeKr == kIOReturnSuccess && enabled == 1u &&
                  awid == NBIF_V6_3_1_SDMA0_AWID &&
                  awaddr == NBIF_V6_3_1_SDMA0_AWADDR_31_28 &&
                  progOffset == wantOffset && progSize == wantSize &&
                  wantSize == idx.sdma_doorbell_range * kSDMAInstanceCount,
              "NBIF S2A entry 2 programs untruncated SDMA0..SDMA1 doorbell window");

        bool allInstancesCovered = true;
        for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
            const uint32_t dw = idx.sdma_engine[i] << 1;
            if ((dw & 1u) != 0u || dw < winStart || (dw + 2u) > winEnd) {
                allInstancesCovered = false;
            }
        }
        check(allInstancesCovered,
              "NBIF S2A entry 2 covers every active sdma_engine[i]<<1 64-bit doorbell");

        bool extSlotsCovered = true;
        for (uint32_t s = 0; s < kSDMAExtSlotCount; ++s) {
            const uint32_t dw = kSDMAExtSlots[s].doorbell_dword;
            if ((dw & 1u) != 0u || dw < winStart || (dw + 2u) > winEnd) {
                extSlotsCovered = false;
            }
            for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
                if (dw == (idx.sdma_engine[i] << 1)) extSlotsCovered = false;
            }
        }
        check(extSlotsCovered,
              "all external SDMA queue doorbell slots fit inside S2A entry 2 without colliding with Queue0");

        const uint32_t ihDw = idx.ih << 1;
        bool noOverlap = (idx.gfx_userqueue_end << 1) < winStart &&
                         (ihDw + 2u <= winStart || ihDw >= winEnd);
        for (uint32_t k = 0; k < 5u; ++k) {
            const uint32_t mesRaw = idx.mes_aggregated[k];
            const uint32_t mesShifted = mesRaw << 1;
            if ((mesRaw >= winStart && mesRaw < winEnd) ||
                (mesShifted >= winStart && mesShifted < winEnd)) {
                noOverlap = false;
            }
        }
        check(noOverlap,
              "NBIF S2A SDMA doorbell window does not overlap CP, IH, or MES doorbells");

        const kern_return_t inst1Kr = nbif_v6_3_1_sdma_doorbell_range(dev, 1, true, 0, 0);
        check(inst1Kr == kIOReturnSuccess && registers[entry2Reg] == raw,
              "NBIF S2A sdma_doorbell_range ignores instance != 0 without mutating entry 2");
        const kern_return_t disKr = nbif_v6_3_1_sdma_doorbell_range(dev, 0, false, 0, 0);
        check(disKr == kIOReturnSuccess &&
                  REG_GET_FIELD(registers[entry2Reg], GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                                S2A_DOORBELL_PORT2_RANGE_SIZE) == 0u,
              "disabling NBIF SDMA doorbell range clears RANGE_SIZE to 0");
    }

    // Expanded NBIF v6.3.1 safety & routing invariants:
    //   1. BAR5 vs SMN indirect boundary
    //   2. 0xFFFFFFFF dead-bus pre-read refusal
    //   3. bar2Phys == 0 self-ring enable refusal
    //   4. Half-written self-ring base readback mismatch forcing CNTL = 0
    //   5. NBIO >= 7.11.4 (_nbif_4_10 BASE_IDX 3) vs NBIO 6.3.1 (BASE_IDX 2) S2A selection
    {
        registers.fill(0u);
        dev.ip.version[static_cast<int>(IPBlock::NBIO)] = {6, 3, 1};
        dev.ip.setBase(IPBlock::NBIO, 2, 0x100u);
        dev.ip.setBase(IPBlock::NBIO, 3, 0x300u);

        // (1) BAR5 vs SMN boundary: when register absDword is past dev.rmmioSize/4,
        // nbif_read_raw/nbif_write_raw route through PCIE_INDEX2/DATA2 (SMN).
        {
            std::array<uint32_t, 0x400> smallBar5{};
            DeviceContext smnDev{};
            smnDev.rmmio = smallBar5.data();
            smnDev.rmmioSize = sizeof(smallBar5);
            smnDev.ip.version[static_cast<int>(IPBlock::NBIO)] = {6, 3, 1};
            smnDev.ip.setBase(IPBlock::NBIO, 2, 0x500u); // past 0x400 -> SMN path
            const uint32_t targetAbs = 0x500u + regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN;
            smallBar5[NBIORegs::BIF_BX1_PCIE_DATA2] = 0u;
            const kern_return_t smnKr = nbif_v6_3_1_enable_doorbell_aperture(smnDev, true);
            check(smnKr == kIOReturnSuccess &&
                      smallBar5[NBIORegs::BIF_BX1_PCIE_INDEX2] == (targetAbs * 4u) &&
                      (smallBar5[NBIORegs::BIF_BX1_PCIE_DATA2] &
                       RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN_MASK) != 0u,
                  "NBIF register past BAR5 boundary routes through SMN PCIE_INDEX2/DATA2");
        }

        // (2) 0xFFFFFFFF dead-bus pre-read refusal: writes nothing, returns kIOReturnIOError.
        {
            const uint32_t aperReg = 0x100u + regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN;
            registers[aperReg] = 0xFFFFFFFFu;
            const kern_return_t deadKr = nbif_v6_3_1_enable_doorbell_aperture(dev, true);
            check(deadKr == kIOReturnIOError && registers[aperReg] == 0xFFFFFFFFu,
                  "NBIF dead-bus 0xFFFFFFFF pre-read refuses aperture enable without writing");

            const uint32_t entry2Reg = 0x100u + regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL;
            registers[entry2Reg] = 0xFFFFFFFFu;
            const kern_return_t deadSdmaKr = nbif_v6_3_1_sdma_doorbell_range(dev, 0, true, 0x200, 40);
            check(deadSdmaKr == kIOReturnIOError && registers[entry2Reg] == 0xFFFFFFFFu,
                  "NBIF dead-bus 0xFFFFFFFF pre-read refuses SDMA S2A programming without writing");
        }

        // (3) bar2Phys == 0 self-ring refusal: writes nothing, returns kIOReturnBadArgument.
        {
            const uint32_t lowReg  = 0x100u + regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW;
            const uint32_t hiReg   = 0x100u + regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH;
            const uint32_t cntlReg = 0x100u + regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL;
            registers[lowReg]  = 0x11111111u;
            registers[hiReg]   = 0x22222222u;
            registers[cntlReg] = 0x33333333u;
            const kern_return_t zeroKr = nbif_v6_3_1_enable_doorbell_selfring_aperture(dev, true, 0ull);
            check(zeroKr == kIOReturnBadArgument &&
                      registers[lowReg] == 0x11111111u &&
                      registers[hiReg] == 0x22222222u &&
                      registers[cntlReg] == 0x33333333u,
                  "NBIF self-ring enable refuses bar2Phys==0 without touching registers");
        }

        // (4) Self-ring enable/disable and base readback failure forcing fail-closed error.
        {
            const uint32_t lowReg  = 0x100u + regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW;
            const uint32_t hiReg   = 0x100u + regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH;
            const uint32_t cntlReg = 0x100u + regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL;
            registers[lowReg] = 0u;
            registers[hiReg] = 0u;
            registers[cntlReg] = 0u;
            const uint64_t phys = 0x0000000180000000ull;
            const kern_return_t okKr = nbif_v6_3_1_enable_doorbell_selfring_aperture(dev, true, phys);
            check(okKr == kIOReturnSuccess &&
                      registers[lowReg] == 0x80000000u &&
                      registers[hiReg] == 0x00000001u &&
                      REG_GET_FIELD(registers[cntlReg], BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL,
                                    DOORBELL_SELFRING_GPA_APER_EN) == 1u &&
                      REG_GET_FIELD(registers[cntlReg], BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL,
                                    DOORBELL_SELFRING_GPA_APER_MODE) == 1u,
                  "NBIF self-ring enable commits 64-bit bar2Phys and sets EN=1 MODE=1");
            const kern_return_t offKr = nbif_v6_3_1_enable_doorbell_selfring_aperture(dev, false, 0ull);
            check(offKr == kIOReturnSuccess && registers[cntlReg] == 0u,
                  "NBIF self-ring disable clears CNTL to 0");

            // Unmapped rmmio fails readback (reads 0xFFFFFFFF) and forces CNTL = 0 (error).
            DeviceContext unmappedDev = dev;
            unmappedDev.rmmio = nullptr;
            unmappedDev.rmmioSize = 0u;
            const kern_return_t badKr = nbif_v6_3_1_enable_doorbell_selfring_aperture(unmappedDev, true, phys);
            check(badKr == kIOReturnIOError,
                  "NBIF self-ring enable fails closed on base readback mismatch");
        }

        // (5) NBIO >= 7.11.4 uses _nbif_4_10 S2A offsets at BASE_IDX 3 (routed via SMN
        // when past BAR5), leaving BASE_IDX 2 NBIF 6.3.1 entries untouched.
        {
            registers.fill(0u);
            dev.ip.version[static_cast<int>(IPBlock::NBIO)] = {7, 11, 4};
            dev.ip.setBase(IPBlock::NBIO, 2, 0x100u);
            dev.ip.setBase(IPBlock::NBIO, 3, 0x1000u);
            const uint32_t oldE0 = 0x100u + regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL;
            const uint32_t oldE3 = 0x100u + regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL;
            const uint32_t newE3 = 0x1000u + regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL_nbif_4_10;
            const kern_return_t gc410 = nbif_v6_3_1_gc_doorbell_init(dev);
            check(gc410 == kIOReturnSuccess &&
                      registers[oldE0] == 0u && registers[oldE3] == 0u &&
                      registers[NBIORegs::BIF_BX1_PCIE_INDEX2] == (newE3 * 4u) &&
                      registers[NBIORegs::BIF_BX1_PCIE_DATA2] == NBIF_V6_3_1_GC_DOORBELL_ENTRY_3_VALUE,
                  "NBIO 7.11.4 selects _nbif_4_10 S2A entries at BASE_IDX 3 without touching BASE_IDX 2");

            const uint32_t oldE2 = 0x100u + regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL;
            const uint32_t newE2 = 0x1000u + regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL_nbif_4_10;
            registers[NBIORegs::BIF_BX1_PCIE_DATA2] = 0u;
            const kern_return_t sdma410 = nbif_v6_3_1_sdma_doorbell_range(dev, 0, true, 0x200, 40);
            check(sdma410 == kIOReturnSuccess && registers[oldE2] == 0u &&
                      registers[NBIORegs::BIF_BX1_PCIE_INDEX2] == (newE2 * 4u) &&
                      registers[NBIORegs::BIF_BX1_PCIE_DATA2] != 0u,
                  "NBIO 7.11.4 routes SDMA S2A entry 2 to BASE_IDX 3 _nbif_4_10 offset");
        }
    }

    // IH v7.0 keeps IH_DOORBELL_RPTR disabled (NBIO ih_doorbell_range is not routed) and
    // commits batched ih_drain() RPTR via BAR5 IH_RB_RPTR MMIO so RPTR_REARM stays reliable.
    {
        DeviceContext ihDev{};
        ihDev.ip.setBase(IPBlock::OSSSYS, 0, 0x200u);
        std::array<uint32_t, 0x1000> ihRegs{};
        alignas(uint64_t) std::array<uint8_t, 0x2000> ihBar2{};
        ihDev.rmmio = ihRegs.data();
        ihDev.rmmioSize = ihRegs.size() * sizeof(uint32_t);
        ihDev.bar2 = ihBar2.data();
        ihDev.bar2Size = ihBar2.size();
        ihDev.doorbell.index.ih = 0x178u;
        ihDev.doorbell.num_kernel_doorbells = 0x321u;

        std::array<uint32_t, 64> ihRing{};
        std::array<uint32_t, 4> ihShadow{};
        IHContext ih{};
        ih.inited = true;
        ih.enabled = true;
        ih.enable_cpu_intr = true;
        ih.ring_bus = 0x100000ull;
        ih.ring_cpu = ihRing.data();
        ih.wptr_shadow_bus = 0x200000ull;
        ih.wptr_shadow_cpu = ihShadow.data();
        ih.ring_size_bytes = static_cast<uint32_t>(ihRing.size() * sizeof(uint32_t));
        ih.ring_size_dwords = static_cast<uint32_t>(ihRing.size());
        ih.ptr_mask = ih.ring_size_bytes - 1u;

        const uint32_t dbReg = 0x200u + IHRegs::IH_DOORBELL_RPTR;
        const uint32_t rptrReg = 0x200u + IHRegs::IH_RB_RPTR;
        ihRegs[dbReg] = 0x12345678u;
        check(ih_enable_ring(ihDev, ih) == kIOReturnSuccess, "ih_enable_ring succeeds with BAR2 mapped");
        check(ihRegs[dbReg] == 0u,
              "IH_DOORBELL_RPTR stays disabled so RPTR_REARM uses MMIO IH_RB_RPTR");

        // Stage 3 IV entries and verify batched ih_drain commits RPTR once via BAR5 MMIO.
        for (uint32_t i = 0u; i < 3u; ++i) {
            ihRing[i * 8u] = 0x0Au | ((181u + i) << 8);
        }
        ihShadow[0] = 3u * kIHEntryBytes;
        ihRegs[rptrReg] = 0xDEADBEEFu;
        uint32_t seenCount = 0u;
        uint32_t srcSum = 0u;
        struct DrainCtx { uint32_t *cnt; uint32_t *sum; } dctx { &seenCount, &srcSum };
        const uint32_t drained = ih_drain(
            ihDev, ih,
            [](const IHEntry &e, void *u) {
                auto *c = static_cast<DrainCtx *>(u);
                ++(*c->cnt);
                *c->sum += e.src_id;
            },
            &dctx);
        const uint32_t dbVal = *reinterpret_cast<const uint32_t *>(ihBar2.data() + ((0x178u << 1) * 4u));
        check(drained == 3u && seenCount == 3u && srcSum == (181u + 182u + 183u) &&
                  ih.rptr == 3u * kIHEntryBytes && ihRegs[rptrReg] == 3u * kIHEntryBytes &&
                  dbVal == 0u,
              "batched ih_drain dispatches all 3 IVs and commits RPTR via BAR5 MMIO without unrouted BAR2 doorbell");

        // Unmapped BAR2 behaves identically.
        ihDev.bar2 = nullptr;
        ihDev.bar2Size = 0u;
        check(ih_enable_ring(ihDev, ih) == kIOReturnSuccess && ihRegs[dbReg] == 0u,
              "ih_enable_ring keeps IH_DOORBELL_RPTR disabled when BAR2 is unmapped");
        ihRing[0] = 0x0Au | (181u << 8);
        ihShadow[0] = kIHEntryBytes;
        const uint32_t drainedMmio = ih_drain(ihDev, ih, nullptr, nullptr);
        check(drainedMmio == 1u && ihRegs[rptrReg] == kIHEntryBytes,
              "ih_drain commits BAR5 IH_RB_RPTR when BAR2 is unmapped");
    }

    std::printf("sdma_doorbell_test: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
