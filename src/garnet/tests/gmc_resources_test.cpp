#include "amdgpu_gmc.h"
#include "amdgpu_field_defs.h"
#include "garnet_native_boot_pure.h"
#include "rdna4_vmid_pool.h"
#include "rebar_pure.h"
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <vector>

namespace amdgpu {
bool fail_dma;
unsigned dma_allocations, dma_frees, slab_destroys;
struct Zeroed { uint64_t offset, bytes; };
struct RegWrite { uint32_t reg, value; };
std::vector<Zeroed> zeroed;
std::map<uint32_t, uint32_t> registers;
std::map<uint32_t, std::deque<uint32_t>> reg_read_queues;
std::vector<RegWrite> reg_writes;
volatile uint32_t gTlb83On { RDNA4_TLB83_OFF };
IOLock *gTlb83Lock { nullptr };
rdna4_tlb83_stats gTlb83S {};
IOLock *gMmhubInvalidateLock { nullptr };
uint64_t mock_now_us = 1000ull;
unsigned dma_tlb_flush_notes = 0u;
IOLock mock_mmhub_lock {};

static uint32_t mock_rreg(const DeviceContext &, uint32_t reg) {
    auto it = reg_read_queues.find(reg);
    if (it != reg_read_queues.end() && !it->second.empty()) {
        const uint32_t v = it->second.front();
        it->second.pop_front();
        return v;
    }
    return registers[reg];
}

static void mock_wreg(const DeviceContext &, uint32_t reg, uint32_t value) {
    registers[reg] = value;
    reg_writes.push_back({reg, value});
}

static bool mock_poll_reg(const DeviceContext &dev, uint32_t reg, uint32_t mask,
                          uint32_t expected, uint64_t timeout_us, uint32_t *outValue = nullptr) {
    uint64_t elapsed = 0ull;
    uint32_t v = 0u;
    while (true) {
        v = mock_rreg(dev, reg);
        if ((v & mask) == expected) {
            if (outValue) *outValue = v;
            return true;
        }
        if (elapsed >= timeout_us) {
            if (outValue) *outValue = v;
            return false;
        }
        elapsed += 1000ull;
        mock_now_us += 1000ull;
    }
}

struct Tlb83IoCtx {
    const DeviceContext *dev;
    uint32_t             ackReg;
};

static uint64_t tlb83_now_us(void *) { return mock_now_us; }
static uint32_t tlb83_rd(void *c) {
    const auto *ctx = static_cast<const Tlb83IoCtx *>(c);
    return mock_rreg(*ctx->dev, ctx->ackReg);
}
static void tlb83_delay1(void *) { mock_now_us += 1ull; }
static void tlb83_sleep1(void *) { mock_now_us += 1000ull; }
static void tlb83_note_off(uint64_t t0, bool acked) {
    const uint64_t t1 = tlb83_now_us(nullptr);
    rdna4_tlb83_note_off(&gTlb83S, acked ? 1u : 0u, t1 >= t0 ? t1 - t0 : 0ull);
}
static IOLock *ensure_mmhub_invalidate_lock() { return &mock_mmhub_lock; }
void dma_telemetry_note_tlb_flush() { ++dma_tlb_flush_notes; }
static inline void gmc_log_sink(const char *, ...) {}

kern_return_t sysmem_alloc(SysMem &memory, uint64_t bytes, uint64_t) {
    if (fail_dma) return kIOReturnNoMemory;
    memory.bus = 0x1ee0a3000ull + (++dma_allocations * 4096);
    memory.size = bytes;
    return kIOReturnSuccess;
}
void sysmem_free(SysMem &memory) {
    if (memory.bus) ++dma_frees;
    memory = {};
}
void vram_slab_destroy(GMCContext &gmc) {
    ++slab_destroys;
    gmc.slab_state = nullptr;
}
void zero_vram(const DeviceContext &, uint64_t offset, uint8_t, uint64_t bytes) {
    zeroed.push_back({offset, bytes});
}
#define GMC_LOG(...) gmc_log_sink(__VA_ARGS__)
#define bar0_memset_vram zero_vram
#define WREG32(dev, reg, value) mock_wreg((dev), (reg), (value))
#define RREG32(dev, reg) mock_rreg((dev), (reg))
#define poll_reg mock_poll_reg
#include "gmc_resources_actual.inc"
#undef poll_reg
#undef RREG32
#undef WREG32
#undef bar0_memset_vram
#undef GMC_LOG
}

int main() {
    using namespace amdgpu;
    unsigned failures = 0;
    const auto expect = [&](bool ok, const char *message) {
        if (!ok) { ++failures; std::printf("FAIL %s\n", message); }
    };
    DeviceContext dev {};
    dev.vramMcBase = 0x8000000000ull;
    dev.vramBase = 32ull << 20;
    dev.vramLimit = 256ull << 20;
    dev.ip.setBase(IPBlock::GC, 0, 0);
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        auto gmc = std::make_unique<GMCContext>();
        gmc->inited = true;
        gmc->vram_start = dev.vramMcBase;
        gmc->real_vram_size = 16ull << 30;
        gmc->gart_size = 1024ull << 20;
        gmc->vram_base_offset = 0x200000000ull;
        fail_dma = scenario == 1;
        dev.vramLimit = scenario == 2 ? dev.vramBase + 0x900000 : 256ull << 20;
        zeroed.clear();
        dma_allocations = dma_frees = 0;
        const auto result = gmc_alloc_resources(dev, *gmc);
        if (scenario != 0) {
            expect(result != kIOReturnSuccess, "allocation failure returned");
            expect(gmc->gart_pt_bus == 0, "failure leaves resources uncommitted");
            gmc_release_resources(*gmc);
            expect(dma_allocations == dma_frees, "failure releases DMA allocation");
            continue;
        }
        expect(result == kIOReturnSuccess, "resource allocation succeeds");
        const auto scratch = gmc->mem_scratch_bus;
        expect(scratch >= dev.vramMC(dev.vramBase) &&
               scratch < dev.vramMC(dev.vramLimit), "scratch is VRAM, not host physical");
        bool cleared = false;
        for (const auto &range : zeroed)
            cleared |= dev.vramMC(range.offset) == scratch && range.bytes >= 4096;
        expect(cleared, "default scratch page is zeroed");
        HubContext hub {};
        hub.ip = IPBlock::GC;
        hub.vm_mc_vm_agp_base = 10;
        hub.vm_mc_vm_agp_bot  = 11;
        hub.vm_mc_vm_agp_top  = 12;
        hub.vm_system_aperture_default_addr_lo = 20;
        hub.vm_system_aperture_default_addr_hi = 21;
        hub.vm_l2_protection_fault_cntl2 = 22;
        gmc->agp_start = 0xFFFFFFFFFFFFull;
        gmc->agp_end   = 0ull;
        registers.clear();
        registers[10] = 0x1234u;
        registers[11] = 0u;
        registers[12] = 0xFFFFu;
        registers[22] = 0u;
        hub_init_system_aperture_regs(dev, *gmc, hub, false);
        const uint64_t programmed = (uint64_t(registers[21]) << 44) |
                                    (uint64_t(registers[20]) << 12);
        expect(programmed == scratch - gmc->vram_start + gmc->vram_base_offset &&
               programmed < gmc->vram_base_offset + gmc->real_vram_size,
               "default register encodes an in-range VRAM address without wrap");
        expect(registers[10] == 0u && registers[11] == 0x00FFFFFFu && registers[12] == 0u,
               "AGP aperture registers disable AGP window");
        expect((registers[22] & MMVM_L2_PROTECTION_FAULT_CNTL2__ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY_MASK) != 0u,
               "PFCNTL2 enables ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY");
        expect(gmc_alloc_resources(dev, *gmc) == kIOReturnSuccess && dma_allocations == 1,
               "repeat allocation keeps one dummy DMA page");
        gmc_release_resources(*gmc);
        gmc_release_resources(*gmc);
        expect(dma_frees == dma_allocations && gmc->mem_scratch_bus == 0,
               "release is complete and idempotent");
    }

    // Dynamic PDB0 geometry validation across 8 / 16 / 32 GiB and fail-closed misaligned/overlapping layouts.
    {
        PDB0Geometry geom {};
        expect(gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 8112ull << 20,
                                         0x8200000000ull, 256ull << 20, 512u, geom) == kIOReturnSuccess &&
               geom.pde_span == (8ull << 30) && geom.idx_ident == 64u &&
               geom.idx_gart == 65u && geom.n_leaves == 1u,
               "8 GiB (8112 MiB) PDB0 computes 1 leaf + GART PDE at [65]");
        expect(gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 8192ull << 20,
                                         0x8200000000ull, 256ull << 20, 512u, geom) == kIOReturnSuccess &&
               geom.idx_gart == 65u && geom.n_leaves == 1u,
               "exact 8 GiB PDB0 computes 1 leaf + GART PDE at [65]");
        expect(gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 16304ull << 20,
                                         0x8400000000ull, 256ull << 20, 512u, geom) == kIOReturnSuccess &&
               geom.idx_gart == 66u && geom.n_leaves == 2u,
               "16 GiB PDB0 computes 2 leaves + GART PDE at [66]");
        expect(gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 32768ull << 20,
                                         0x8800000000ull, 256ull << 20, 512u, geom) == kIOReturnSuccess &&
               geom.idx_gart == 68u && geom.n_leaves == 4u,
               "32 GiB PDB0 computes 4 leaves + GART PDE at [68]");
        expect(gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 12288ull << 20,
                                         0x8300000000ull, 256ull << 20, 512u, geom) == kIOReturnUnsupported,
               "misaligned 12 GiB gart_start (0x8300000000) is refused");
        expect(gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 12208ull << 20,
                                         0x8400000000ull, 256ull << 20, 512u, geom) == kIOReturnSuccess &&
               geom.idx_gart == 66u && geom.n_leaves == 2u &&
               gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 12288ull << 20,
                                         0x8400000000ull, 256ull << 20, 512u, geom) == kIOReturnSuccess &&
               geom.idx_gart == 66u && geom.n_leaves == 2u,
               "12 GiB RX 9070 GRE PDB0 with 8 GiB-aligned gart_start (0x8400000000) computes 2 leaves + GART PDE at [66]");
        expect(gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 16384ull << 20,
                                         0x8200000000ull, 256ull << 20, 512u, geom) == kIOReturnUnsupported,
               "identity leaves overlapping GART PDE are refused");
        expect(gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 8192ull << 20,
                                         0x8000000000ull + (512ull * (8ull << 30)),
                                         256ull << 20, 512u, geom) == kIOReturnNoSpace,
               "idx_gart >= kGMCPDB0Entries returns kIOReturnNoSpace");
        expect(gmc_pdb0_compute_geometry(9u, 0x8000000000ull, 8192ull << 20,
                                         0x8200000000ull, 256ull << 20, 512u, geom) == kIOReturnUnsupported &&
               gmc_pdb0_compute_geometry(12u, 0x4000000000ull, 8192ull << 20,
                                         0x8200000000ull, 256ull << 20, 512u, geom) == kIOReturnUnsupported &&
               gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 8192ull << 20,
                                         0x8200000000ull, 16ull << 30, 512u, geom) == kIOReturnUnsupported &&
               gmc_pdb0_compute_geometry(12u, 0x8000000000ull, 0ull,
                                         0x8200000000ull, 256ull << 20, 512u, geom) == kIOReturnUnsupported,
               "wrong block_size / vram_start / gart_size / zero vram are refused");
    }
    // S1b intentional fault-leg safety gate: refuse when CRASH_ON_* or CP halt-on-fault is active.
    {
        expect(!rdna4native::fault_leg_allowed(0x00000001u, 0x20400400u),
               "CP_DEBUG with CPG_UTCL1_ERROR_HALT_DISABLE clear refuses S1b fault leg");
        expect(rdna4native::fault_leg_allowed(0x00000001u, 0x20408400u),
               "clean L2 fault cntl + CPG_UTCL1_ERROR_HALT_DISABLE set allows S1b fault leg");
        expect(!rdna4native::fault_leg_allowed(0x40000001u, 0x20408400u) &&
               !rdna4native::fault_leg_allowed(0x80000001u, 0x20408400u),
               "CRASH_ON_NO_RETRY_FAULT or CRASH_ON_RETRY_FAULT refuses S1b fault leg");
        expect(!rdna4native::fault_leg_allowed(0xFFFFFFFFu, 0x20408400u) &&
               !rdna4native::fault_leg_allowed(0x00000001u, 0xFFFFFFFFu),
               "MMIO 0xFFFFFFFF read refuses S1b fault leg");
    }
    // Batched multi-VMID TLB invalidation (GC TLB83 ON/OFF + MMHUB semaphore/ACK + vmid_mask==0 rejection).
    {
        pthread_mutex_init(&mock_mmhub_lock.mutex, nullptr);
        DeviceContext tdev {};
        tdev.ip.setBase(IPBlock::GC, 0, 0x10000u);
        tdev.ip.setBase(IPBlock::MMHUB, 0, 0x20000u);
        tdev.gfxoffGuardNeeded = false;
        tdev.gfxoffPowerQuarantined = false;

        GMCContext tgmc {};
        HubContext gcHub {};
        gcHub.ip = IPBlock::GC;
        gcHub.base_idx = 0;
        gcHub.inited = true;
        gcHub.vm_invalidate_eng0_req = 0x1647u;
        gcHub.vm_invalidate_eng0_ack = 0x1659u;
        gcHub.eng_distance = 1u;
        const uint32_t gcReqReg = 0x10000u + gcHub.vm_invalidate_eng0_req + kGartInvalidateEngine;
        const uint32_t gcAckReg = 0x10000u + gcHub.vm_invalidate_eng0_ack + kGartInvalidateEngine;

        HubContext mmHub {};
        mmHub.ip = IPBlock::MMHUB;
        mmHub.base_idx = 0;
        mmHub.inited = true;
        mmHub.vm_invalidate_eng0_sem = 0x0563u;
        mmHub.vm_invalidate_eng0_req = 0x0587u;
        mmHub.vm_invalidate_eng0_ack = 0x05ABu;
        mmHub.eng_distance = 1u;
        const uint32_t mmSemReg = 0x20000u + mmHub.vm_invalidate_eng0_sem + kGartInvalidateEngine;
        const uint32_t mmReqReg = 0x20000u + mmHub.vm_invalidate_eng0_req + kGartInvalidateEngine;
        const uint32_t mmAckReg = 0x20000u + mmHub.vm_invalidate_eng0_ack + kGartInvalidateEngine;

        const uint16_t mesMask = static_cast<uint16_t>(rdna4vmid::kMesGfxhubVmidMask);
        expect(mesMask == 0x00FEu, "kMesGfxhubVmidMask covers VMIDs 1..7 (0x00FE)");

        // 1. Reject vmid_mask == 0 and flush_type > 7 with zero MMIO writes.
        registers.clear();
        reg_read_queues.clear();
        reg_writes.clear();
        expect(gmc_flush_gpu_tlb_mask_awake(tdev, tgmc, gcHub, 0u, 0u) == kIOReturnBadArgument &&
               gmc_flush_gpu_tlb_mask_awake(tdev, tgmc, mmHub, 0u, 0u) == kIOReturnBadArgument &&
               gmc_flush_gpu_tlb_mask_awake(tdev, tgmc, gcHub, mesMask, 8u) == kIOReturnBadArgument &&
               gmc_flush_gpu_tlb_awake(tdev, tgmc, gcHub, 16u, 0u) == kIOReturnBadArgument &&
               reg_writes.empty(),
               "vmid_mask==0, flush_type>7, and vmid>=16 are rejected with zero MMIO writes");

        // 2. Single-write batched GC flush under TLB83 ON waits for all bits in mesMask (0x00FE).
        gTlb83On = RDNA4_TLB83_ON;
        gTlb83S = {};
        dma_tlb_flush_notes = 0u;
        registers.clear();
        reg_read_queues.clear();
        reg_writes.clear();
        reg_read_queues[gcAckReg] = { 0x0002u, 0x001Eu, 0x007Eu, mesMask };
        const kern_return_t krOn = gmc_flush_gpu_tlb_mask_awake(tdev, tgmc, gcHub, mesMask, 0u);
        const uint32_t expectedReqFlags =
            MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PTES_MASK |
            MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE0_MASK |
            MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE1_MASK |
            MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L2_PDE2_MASK |
            MMVM_INVALIDATE_ENG0_REQ__INVALIDATE_L1_PTES_MASK;
        expect(krOn == kIOReturnSuccess &&
               reg_writes.size() == 1u &&
               reg_writes[0].reg == gcReqReg &&
               reg_writes[0].value == (expectedReqFlags | mesMask) &&
               reg_read_queues[gcAckReg].empty() &&
               dma_tlb_flush_notes == 1u,
               "GC TLB83 ON issues one batched write for 0x00FE and waits until every ACK bit sets");

        // 3. Single-write batched GC flush under TLB83 OFF also waits for full multi-bit ACK.
        gTlb83On = RDNA4_TLB83_OFF;
        registers.clear();
        reg_read_queues.clear();
        reg_writes.clear();
        reg_read_queues[gcAckReg] = { 0x000Eu, 0x00FEu };
        const kern_return_t krOff = gmc_flush_gpu_tlb_mask_awake(tdev, tgmc, gcHub, mesMask, 2u);
        expect(krOff == kIOReturnSuccess &&
               reg_writes.size() == 1u &&
               reg_writes[0].reg == gcReqReg &&
               reg_writes[0].value == (expectedReqFlags | (2u << MMVM_INVALIDATE_ENG0_REQ__FLUSH_TYPE__SHIFT) | mesMask) &&
               reg_read_queues[gcAckReg].empty(),
               "GC TLB83 OFF issues one batched write with flush_type and waits for full multi-bit ACK");

        // 4. Partial ACK missing one bit times out cleanly.
        gTlb83On = RDNA4_TLB83_ON;
        registers.clear();
        reg_read_queues.clear();
        reg_writes.clear();
        registers[gcAckReg] = mesMask & static_cast<uint16_t>(~(1u << 7));
        expect(gmc_flush_gpu_tlb_mask_awake(tdev, tgmc, gcHub, mesMask, 0u) == kIOReturnTimeout &&
               reg_writes.size() == 1u,
               "GC batched flush times out when any requested VMID ACK bit stays clear");

        // 5. Hot-unplug 0xFFFFFFFF ACK returns kIOReturnNotAttached.
        registers[gcAckReg] = 0xFFFFFFFFu;
        expect(gmc_flush_gpu_tlb_mask_awake(tdev, tgmc, gcHub, mesMask, 0u) == kIOReturnNotAttached,
               "GC batched flush fails closed with kIOReturnNotAttached on 0xFFFFFFFF ACK");

        // 6. Batched MMHUB flush acquires semaphore, issues 1 write with multi-bit mask, waits for full ACK, releases semaphore.
        registers.clear();
        reg_read_queues.clear();
        reg_writes.clear();
        const uint16_t mmMask = static_cast<uint16_t>((1u << 0) | (1u << 15));
        reg_read_queues[mmSemReg] = { 0u, 1u };
        reg_read_queues[mmAckReg] = { 0x0001u, 0x8000u, mmMask };
        const kern_return_t krMm = gmc_flush_gpu_tlb_mask_awake(tdev, tgmc, mmHub, mmMask, 0u);
        expect(krMm == kIOReturnSuccess &&
               reg_writes.size() == 2u &&
               reg_writes[0].reg == mmReqReg &&
               reg_writes[0].value == (expectedReqFlags | mmMask) &&
               reg_writes[1].reg == mmSemReg &&
               reg_writes[1].value == 0u &&
               reg_read_queues[mmSemReg].empty() &&
               reg_read_queues[mmAckReg].empty(),
               "MMHUB batched flush acquires sem, writes 1 request, waits for full multi-bit ACK, and releases sem");

        // 7. Single-VMID helper preserves exact single-bit request & ACK semantics.
        gTlb83On = RDNA4_TLB83_ON;
        registers.clear();
        reg_read_queues.clear();
        reg_writes.clear();
        reg_read_queues[gcAckReg] = { 0u, (1u << 9) };
        expect(gmc_flush_gpu_tlb_awake(tdev, tgmc, gcHub, 9u, 0u) == kIOReturnSuccess &&
               reg_writes.size() == 1u &&
               reg_writes[0].value == (expectedReqFlags | (1u << 9)),
               "single-VMID gmc_flush_gpu_tlb_awake emits exact single-bit mask");

        pthread_mutex_destroy(&mock_mmhub_lock.mutex);
    }
    std::printf("GMC resources: %u failed; production allocation/register code\n", failures);
    return failures ? 1 : 0;
}
