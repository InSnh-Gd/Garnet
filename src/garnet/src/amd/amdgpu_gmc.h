// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_gmc.h) with Garnet ReBAR dual-pool layout, dynamic PDB0
// geometry, GFX12 PRT PTE flags, TLB83 bounded spin-poll, and VMID helpers.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amdgpu_ip.h"
#include "amdgpu_regs.h"
#include "amdgpu_sysmem.h"
#include "amdgpu_vram.h"
#include "gmc_tlb83_pure.h"

namespace amdgpu {

struct VramSlabRuntime;

// High-VRAM top reserve (PSP TMR + IP discovery + VBIOS + firmware + safety margin).
constexpr uint64_t kVramHiTotalReserve  = (512ULL + 256ULL) << 20; // 768 MiB
constexpr uint64_t kFallbackVisibleVRAM = 256ULL << 20;
constexpr uint32_t kGMCPDB0Entries      = 512u;
constexpr uint32_t kGartInvalidateEngine = 17u;

struct PDB0Geometry {
    uint64_t pde_span  = 0;
    uint32_t idx_ident = 0;
    uint32_t idx_gart  = 0;
    uint32_t n_leaves  = 0;
};

struct HubContext {
    IPBlock  ip           = IPBlock::GC;
    int      base_idx     = 0;
    bool     inited       = false;
    bool     gart_enabled = false;

    uint32_t vm_l2_cntl  = 0;
    uint32_t vm_l2_cntl2 = 0;
    uint32_t vm_l2_cntl3 = 0;
    uint32_t vm_l2_cntl4 = 0;
    uint32_t vm_l2_cntl5 = 0;
    uint32_t vm_l2_bank_select_reserved_cid2 = 0;

    uint32_t vm_l2_protection_fault_cntl            = 0;
    uint32_t vm_l2_protection_fault_cntl2           = 0;
    uint32_t vm_l2_protection_fault_status          = 0;
    uint32_t vm_l2_protection_fault_addr_lo         = 0;
    uint32_t vm_l2_protection_fault_addr_hi         = 0;
    uint32_t vm_l2_protection_fault_default_addr_lo = 0;
    uint32_t vm_l2_protection_fault_default_addr_hi = 0;

    uint32_t vm_l2_context1_identity_aperture_low_lo  = 0;
    uint32_t vm_l2_context1_identity_aperture_low_hi  = 0;
    uint32_t vm_l2_context1_identity_aperture_high_lo = 0;
    uint32_t vm_l2_context1_identity_aperture_high_hi = 0;
    uint32_t vm_l2_context_identity_physical_offset_lo = 0;
    uint32_t vm_l2_context_identity_physical_offset_hi = 0;

    uint32_t vm_mc_vm_fb_location_base = 0;
    uint32_t vm_mc_vm_fb_location_top  = 0;
    uint32_t vm_mc_vm_fb_offset        = 0;
    uint32_t vm_mc_vm_agp_base         = 0;
    uint32_t vm_mc_vm_agp_bot          = 0;
    uint32_t vm_mc_vm_agp_top          = 0;

    uint32_t vm_system_aperture_low_addr        = 0;
    uint32_t vm_system_aperture_high_addr       = 0;
    uint32_t vm_system_aperture_default_addr_lo = 0;
    uint32_t vm_system_aperture_default_addr_hi = 0;
    uint32_t vm_mc_vm_mx_l1_tlb_cntl            = 0;

    uint32_t ctx0_cntl        = 0;
    uint32_t ctx0_pt_base_lo  = 0;
    uint32_t ctx0_pt_base_hi  = 0;
    uint32_t ctx0_pt_start_lo = 0;
    uint32_t ctx0_pt_start_hi = 0;
    uint32_t ctx0_pt_end_lo   = 0;
    uint32_t ctx0_pt_end_hi   = 0;

    uint32_t ctx1_cntl         = 0;
    uint32_t ctx1_pt_start_lo  = 0;
    uint32_t ctx1_pt_start_hi  = 0;
    uint32_t ctx1_pt_end_lo    = 0;
    uint32_t ctx1_pt_end_hi    = 0;
    uint32_t ctx_distance      = 1;
    uint32_t ctx_addr_distance = 2;

    uint32_t vm_invalidate_eng0_sem           = 0;
    uint32_t vm_invalidate_eng0_req           = 0;
    uint32_t vm_invalidate_eng0_ack           = 0;
    uint32_t vm_invalidate_eng0_addr_range_lo = 0;
    uint32_t vm_invalidate_eng0_addr_range_hi = 0;
    uint32_t eng_distance                     = 1;
    uint32_t eng_addr_distance                = 2;
};

struct GMCContext {
    bool     inited            = false;
    uint64_t real_vram_size    = 0;
    uint64_t visible_vram_size = 0;
    uint64_t vram_start        = 0;
    uint64_t vram_end          = 0;
    uint64_t fb_start          = 0;
    uint64_t fb_end            = 0;
    uint64_t vram_base_offset  = 0;

    uint64_t gart_start        = 0;
    uint64_t gart_end          = 0;
    uint64_t gart_size         = 0;
    uint64_t agp_start         = 0;
    uint64_t agp_end           = 0;
    uint64_t agp_size          = 0;

    uint32_t num_level         = 3;
    uint32_t block_size        = 9;
    uint64_t max_pfn           = (1ULL << 48) >> 12;

    uint64_t gart_pt_vram_offset     = 0;
    uint64_t gart_pt_bus             = 0;
    uint64_t gart_pt_size            = 0;
    uint64_t gart_bump_start         = 0;
    uint64_t gart_bump_offset        = 0;
    bool     gart_high_bump          = false;
    bool     pdb0_want               = false;
    bool     pdb0_active             = false;
    uint64_t pdb0_mc                 = 0;
    uint64_t pdb0_vram_offset        = 0;
    uint64_t pdb0_bus                = 0;
    uint64_t mem_scratch_vram_offset = 0;
    uint64_t mem_scratch_bus         = 0;
    uint64_t dummy_page_bus          = 0;
    SysMem   dummy_page {};

    HubContext gfxhub {};
    HubContext mmhub {};

    VRAMBumpAllocator vram_alloc {};
    VRAMBumpAllocator vram_alloc_hi {};
    VramSlabRuntime  *slab_state   = nullptr;
    uint64_t          vram_hi_base = 0;
    uint64_t          vram_hi_size = 0;
};

constexpr uint64_t kGMCScratchBytes = 4096ULL;

// Switch 83 TLB spin-poll control & counters (gmc_v12_0.cpp).
extern volatile uint32_t  gTlb83On;
extern IOLock            *gTlb83Lock;
extern rdna4_tlb83_stats  gTlb83S;
extern IOLock            *gMmhubInvalidateLock;

// Core GMC v12.0 operations (gmc_v12_0.cpp).
kern_return_t gmc_mmhub_offsets_init(GMCContext &gmc);
kern_return_t gmc_gfxhub_offsets_init(GMCContext &gmc);
kern_return_t gmc_mc_init(DeviceContext &dev, GMCContext &gmc);
kern_return_t gmc_alloc_resources(const DeviceContext &dev, GMCContext &gmc);
void          gmc_release_resources(GMCContext &gmc);
kern_return_t gmc_vram_alloc_init(DeviceContext &dev, GMCContext &gmc);
kern_return_t gmc_mmhub_gart_enable(DeviceContext &dev, GMCContext &gmc);
kern_return_t gmc_gfxhub_gart_enable(DeviceContext &dev, GMCContext &gmc);
kern_return_t gmc_set_fault_enable_default(DeviceContext &dev, const HubContext &hub, bool value);
kern_return_t gmc_init(DeviceContext &dev, GMCContext &gmc);
kern_return_t gmc_flush_gpu_tlb_mask(DeviceContext &dev, const GMCContext &gmc,
                                     const HubContext &hub, uint16_t vmid_mask,
                                     uint32_t flush_type = 0);
kern_return_t gmc_flush_gpu_tlb_mask_awake(DeviceContext &dev, const GMCContext &gmc,
                                           const HubContext &hub, uint16_t vmid_mask,
                                           uint32_t flush_type = 0);
kern_return_t gmc_flush_gpu_tlb(DeviceContext &dev, const GMCContext &gmc,
                                const HubContext &hub, uint32_t vmid,
                                uint32_t flush_type = 0);
kern_return_t gmc_flush_gpu_tlb_awake(DeviceContext &dev, const GMCContext &gmc,
                                      const HubContext &hub, uint32_t vmid,
                                      uint32_t flush_type = 0);
uint64_t      gmc_vm_pte_flags(uint64_t flags, bool prt);

// Companion VMID / GART bind / HDP / fault helpers (gmc_v12_0_vmid.cpp).
kern_return_t gmc_hdp_flush(const DeviceContext &dev);
kern_return_t gmc_bind_existing(DeviceContext &dev, GMCContext &gmc,
                                uint64_t phys_addr, uint64_t size_bytes,
                                uint64_t *out_mc_addr);
void          gmc_clear_vm_faults(const DeviceContext &dev, const GMCContext &gmc);
void          gmc_clear_vm_faults_awake(const DeviceContext &dev, const GMCContext &gmc);
void          gmc_log_vm_faults(const DeviceContext &dev, const GMCContext &gmc);

} // namespace amdgpu
