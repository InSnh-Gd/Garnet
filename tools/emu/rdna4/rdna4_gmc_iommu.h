/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_gmc_iommu.h: GMC 12.0 + MMHUB/GFXHUB VMID 0 PDB0 GART + MMHUB VMID 15
 * 4-level GPUVM page-table walker (validating PTE.DCC bit 58 and VRAM-only
 * boundary) + strict multi-domain IOMMU/DMAR address translator & UAF trap.
 */
#ifndef GARNET_RDNA4_GMC_IOMMU_H
#define GARNET_RDNA4_GMC_IOMMU_H

#include "rdna4_emu_types.h"
#include "rdna4_pci_rom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- IOMMU / DMAR Configuration ---- */
#define RDNA4_IOMMU_DOMAIN_GPU         0u /* PCI Function 0: RDNA 4 GPU */
#define RDNA4_IOMMU_DOMAIN_HDAU        1u /* PCI Function 1: GarnetHDAU (1002:ab40) */
#define RDNA4_IOMMU_MAX_DOMAINS        4u
#define RDNA4_IOMMU_MAX_MAPPINGS       128u
#define RDNA4_IOMMU_TOMBSTONE_CAP      64u

/* ---- GFX12 PTE Flags (aligned with src/garnet/src/amd/amdgpu_ip.h) ---- */
#define RDNA4_PTE_VALID                (1ULL << 0)
#define RDNA4_PTE_SYSTEM               (1ULL << 1)
#define RDNA4_PTE_SNOOPED              (1ULL << 2)
#define RDNA4_PTE_EXECUTABLE           (1ULL << 4)
#define RDNA4_PTE_READABLE             (1ULL << 5)
#define RDNA4_PTE_WRITEABLE            (1ULL << 6)
#define RDNA4_PTE_PRT_GFX12            (1ULL << 56)
#define RDNA4_PTE_DCC_GFX12            (1ULL << 58)
#define RDNA4_PTE_IS_PTE               (1ULL << 63)
#define RDNA4_PTE_ADDR_MASK            0x0000FFFFFFFFF000ULL

/* ---- MMHUB v4.1.0 Register Offsets (relative to RDNA4_MMHUB_BASE) ---- */
#define RDNA4_MMHUB_FB_OFFSET          0x04C7u
#define RDNA4_MMHUB_L2_PF_STATUS       0x04F1u
#define RDNA4_MMHUB_L2_PF_ADDR_LO      0x04F2u
#define RDNA4_MMHUB_L2_PF_ADDR_HI      0x04F3u
#define RDNA4_MMHUB_FB_LOCATION_BASE   0x0554u
#define RDNA4_MMHUB_FB_LOCATION_TOP    0x0555u
#define RDNA4_MMHUB_CTX0_CNTL          0x0564u /* stride 1 for VMID 0..15 */
#define RDNA4_MMHUB_CTX0_PT_BASE_LO    0x05CFu /* stride 2 for VMID 0..15 */
#define RDNA4_MMHUB_CTX0_PT_BASE_HI    0x05D0u
#define RDNA4_MMHUB_CTX0_PT_START_LO   0x05EFu /* stride 2 */
#define RDNA4_MMHUB_CTX0_PT_START_HI   0x05F0u
#define RDNA4_MMHUB_CTX0_PT_END_LO     0x060Fu /* stride 2 */
#define RDNA4_MMHUB_CTX0_PT_END_HI     0x0610u
#define RDNA4_MMHUB_INV_ENG0_REQ       0x0587u
#define RDNA4_MMHUB_INV_ENG0_ACK       0x0599u

#define RDNA4_VM_NUM_VMIDS             16u

typedef struct rdna4_iommu_mapping {
    bool     active;
    uint32_t domain_id;
    uint64_t iova;
    size_t   size;
    uint8_t *host_ptr;
    bool     readable;
    bool     writable;
} rdna4_iommu_mapping_t;

typedef struct rdna4_iommu_tombstone {
    bool     valid;
    uint32_t domain_id;
    uint64_t iova;
    size_t   size;
} rdna4_iommu_tombstone_t;

typedef struct rdna4_iommu_state {
    bool                    strict_enabled;
    rdna4_iommu_mapping_t   maps[RDNA4_IOMMU_MAX_MAPPINGS];
    rdna4_iommu_tombstone_t tombstones[RDNA4_IOMMU_TOMBSTONE_CAP];
    uint32_t                tombstone_head;
    uint64_t                dma_reads;
    uint64_t                dma_writes;
    uint64_t                faults;
    rdna4_host_dma_ops_t    host_ops;
} rdna4_iommu_state_t;

typedef struct rdna4_vm_context {
    uint32_t cntl;           /* bit 0 = enable, bits [2:1] = page_table_depth (0=1-lvl..3=4-lvl) */
    uint64_t pt_base_addr;   /* Root page table VRAM offset / MC addr */
    uint64_t pt_start_pfn;
    uint64_t pt_end_pfn;
} rdna4_vm_context_t;

typedef struct rdna4_vm_walk_result {
    bool     ok;
    bool     is_system;      /* true = host IOVA (IOMMU Domain 0), false = VRAM offset */
    bool     dcc_enabled;    /* PTE.DCC (bit 58) */
    bool     prt_leaf;       /* PTE.PRT_GFX12 (bit 56) */
    bool     readable;
    bool     writable;
    uint32_t levels_walked;  /* 1..4 */
    uint64_t phys_addr;      /* VRAM byte offset or host IOVA */
    uint64_t raw_pte;
} rdna4_vm_walk_result_t;

typedef struct rdna4_gmc_iommu_ctx {
    const rdna4_sku_profile_t *sku;
    rdna4_pci_rom_state_t     *pci;
    rdna4_trap_log_t          *traps;
    rdna4_iommu_state_t        iommu;

    /* MMHUB + GFXHUB state */
    uint32_t                   fb_location_base;
    uint32_t                   fb_location_top;
    uint32_t                   fb_offset;
    uint32_t                   l2_pf_status;
    uint32_t                   l2_pf_addr_lo;
    uint32_t                   l2_pf_addr_hi;
    uint32_t                   tlb_inv_ack;
    uint32_t                   tlb_flush_count;
    rdna4_vm_context_t         vm[RDNA4_VM_NUM_VMIDS];
} rdna4_gmc_iommu_ctx_t;

void rdna4_gmc_iommu_init(rdna4_gmc_iommu_ctx_t *ctx,
                          const rdna4_sku_profile_t *sku,
                          rdna4_pci_rom_state_t *pci,
                          rdna4_trap_log_t *traps,
                          const rdna4_host_dma_ops_t *host_ops);
void rdna4_gmc_iommu_reset(rdna4_gmc_iommu_ctx_t *ctx, bool clear_iommu_maps);

/* ---- Strict IOMMU / DMAR API ---- */
bool rdna4_iommu_map(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id,
                     uint64_t iova, void *host_ptr, size_t size,
                     bool readable, bool writable);
bool rdna4_iommu_unmap(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id, uint64_t iova);

bool rdna4_iommu_dma_read(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id,
                          uint64_t iova, void *dst, size_t len, const char *origin);
bool rdna4_iommu_dma_write(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id,
                           uint64_t iova, const void *src, size_t len, const char *origin);

/* ---- GPUVM Page-Table Walker (VMID 0 PDB0 GART & VMID 1..15 4-level MMHUB/GFXHUB) ---- */
bool rdna4_gmc_vm_walk(rdna4_gmc_iommu_ctx_t *ctx, uint32_t vmid,
                       uint64_t gpu_va, bool is_write, const char *origin,
                       rdna4_vm_walk_result_t *out);

bool rdna4_gmc_vm_read(rdna4_gmc_iommu_ctx_t *ctx, uint32_t vmid,
                       uint64_t gpu_va, void *dst, size_t len, const char *origin);
bool rdna4_gmc_vm_write(rdna4_gmc_iommu_ctx_t *ctx, uint32_t vmid,
                        uint64_t gpu_va, const void *src, size_t len, const char *origin);

/* ---- GMC MMIO Register Dispatch ---- */
bool rdna4_gmc_mmio_read(rdna4_gmc_iommu_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val);
bool rdna4_gmc_mmio_write(rdna4_gmc_iommu_ctx_t *ctx, uint32_t reg_dw, uint32_t val);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RDNA4_GMC_IOMMU_H */
