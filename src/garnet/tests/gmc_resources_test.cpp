#include "amdgpu_gmc.h"
#include "amdgpu_field_defs.h"
#include "garnet_native_boot_pure.h"
#include "rebar_pure.h"
#include <cstdio>
#include <map>
#include <memory>
#include <vector>

namespace amdgpu {
bool fail_dma;
unsigned dma_allocations, dma_frees, slab_destroys;
struct Zeroed { uint64_t offset, bytes; };
std::vector<Zeroed> zeroed;
std::map<uint32_t, uint32_t> registers;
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
#define GMC_LOG(...) ((void)0)
#define bar0_memset_vram zero_vram
#define WREG32(dev, reg, value) (registers[(reg)] = (value))
#define RREG32(dev, reg) (registers[(reg)])
#include "gmc_resources_actual.inc"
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
    std::printf("GMC resources: %u failed; production allocation/register code\n", failures);
    return failures ? 1 : 0;
}
