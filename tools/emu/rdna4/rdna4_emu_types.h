/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_emu_types.h: Shared types, SKU descriptors, register base offsets,
 * fault/invariant trap codes, and DMA/IOMMU callback contracts for the
 * modular virtual RDNA 4 hardware platform.
 */
#ifndef GARNET_RDNA4_EMU_TYPES_H
#define GARNET_RDNA4_EMU_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- PCI Identifiers (AMD RDNA 4) ---- */
#define RDNA4_PCI_VENDOR_AMD          0x1002u
#define RDNA4_PCI_DEV_NAVI44          0x7590u /* RX 9060 XT */
#define RDNA4_PCI_DEV_NAVI48_XT       0x7550u /* RX 9070 / RX 9070 XT */
#define RDNA4_PCI_DEV_NAVI48_PRO      0x7551u /* AI PRO R9700 */
#define RDNA4_PCI_DEV_HDAU            0xAB40u /* Companion PCI Function 1 HDA Audio */

#define RDNA4_PCI_REV_C0              0xC0u
#define RDNA4_PCI_CLASS_VGA           0x030000u
#define RDNA4_PCI_CLASS_HDA           0x040300u

/* ---- Supported SKU Profiles ---- */
typedef enum rdna4_sku_id {
    RDNA4_SKU_NAVI44_FULL_BAR = 0,   /* 0x7590, 16 GiB VRAM, 16 GiB Full-BAR (ReBAR) */
    RDNA4_SKU_NAVI44_SMALL_BAR,      /* 0x7590, 16 GiB VRAM, 256 MiB Small-BAR */
    RDNA4_SKU_NAVI48_16G_FULL_BAR,   /* 0x7550, 16 GiB VRAM, 16 GiB Full-BAR (ReBAR) */
    RDNA4_SKU_NAVI48_16G_SMALL_BAR,  /* 0x7550, 16 GiB VRAM, 256 MiB Small-BAR */
    RDNA4_SKU_NAVI48_32G_FULL_BAR,   /* 0x7551, 32 GiB VRAM, 32 GiB Full-BAR (ReBAR) */
    RDNA4_SKU_NAVI48_32G_SMALL_BAR,  /* 0x7551, 32 GiB VRAM, 256 MiB Small-BAR */
    RDNA4_SKU_COUNT
} rdna4_sku_id_t;

typedef struct rdna4_sku_profile {
    rdna4_sku_id_t id;
    const char    *name;
    uint16_t       vendor_id;
    uint16_t       device_id;
    uint8_t        rev_id;
    uint16_t       subsys_vendor_id;
    uint16_t       subsys_device_id;
    bool           is_navi48;
    bool           small_bar;
    uint64_t       vram_total_bytes;   /* Logical VRAM size (16 GiB or 32 GiB) */
    uint64_t       bar0_visible_bytes; /* CPU-visible BAR0 window (Full or 256 MiB) */
    uint64_t       bar2_doorbell_bytes;/* Doorbell BAR2 size (8 MiB) */
    uint64_t       bar5_mmio_bytes;    /* Register MMIO BAR5 size (1 MiB) */
    uint32_t       umc_channels;       /* 16 (Navi 44) or 32 (Navi 48) */
    uint32_t       mall_mib;           /* 32 MiB (Navi 44) or 64 MiB (Navi 48) */
    uint32_t       num_se;
    uint32_t       num_cu_total;
    uint8_t        gc_major, gc_minor, gc_rev;
    uint8_t        mp0_major, mp0_minor, mp0_rev;
    uint8_t        mp1_major, mp1_minor, mp1_rev;
    uint32_t       smu_driver_if_ver;  /* 0x31 (Navi 44) or 0x34 (Navi 48) */
    uint32_t       default_ppt_watts;  /* 160 W (Navi 44), 304 W (7550), 300 W (7551) */
    int16_t        od_ppt_min_pct;     /* -30% */
    int16_t        od_ppt_max_pct;     /* +10% */
    uint32_t       dcn_num_pipes;      /* 4 */
    uint32_t       dcn_crb_segments;   /* 21 x 64 KiB = 1344 KiB */
    uint32_t       dp_port_count;      /* 1 (Navi 44) or 2 (Navi 48) */
    uint32_t       hdmi_port_count;    /* 2 */
} rdna4_sku_profile_t;

const rdna4_sku_profile_t *rdna4_get_sku_profile(rdna4_sku_id_t sku);

/* ---- IP Block Register Dword Base Addresses (BAR5 dword offsets) ----
 * Aligned with Garnet's src/garnet/src/amd/amdgpu_ip.h and src/garnet/src/dcn/ headers.
 */
#define RDNA4_BAR5_MMIO_BYTES         (1024u * 1024u) /* 1 MiB = 0x40000 dwords */
#define RDNA4_BAR2_DOORBELL_BYTES     (8u * 1024u * 1024u)
#define RDNA4_VRAM_MC_BASE            0x0000008000000000ULL /* 512 GiB MC base */

/* Indirect VRAM & bootstrap registers (BAR5 dword offsets) */
#define RDNA4_REG_MM_INDEX            0x00000000u
#define RDNA4_REG_MM_DATA             0x00000001u
#define RDNA4_REG_MM_INDEX_HI         0x00000006u
#define RDNA4_REG_DRIVER_SCRATCH_0    0x00000094u
#define RDNA4_REG_DRIVER_SCRATCH_1    0x00000095u
#define RDNA4_REG_DRIVER_SCRATCH_2    0x00000096u
#define RDNA4_REG_RCC_CONFIG_MEMSIZE  0x00000DE3u

/* DMU / DCN 4.01 segment bases (BAR5 dword offsets) */
#define RDNA4_DMU_SEG1_BASE           0x000000C0u
#define RDNA4_DMU_SEG2_BASE           0x000034C0u
#define RDNA4_DMU_SEG3_BASE           0x00009000u

/* GC 12.0 / MES 12.1 bases (BAR5 dword offsets) */
#define RDNA4_GC_SEG0_BASE            0x0000A000u
#define RDNA4_GC_SEG1_BASE            0x0000E000u

/* MMHUB 4.1.0 & GFXHUB bases (BAR5 dword offsets) */
#define RDNA4_MMHUB_BASE              0x0001A000u
#define RDNA4_GFXHUB_BASE             0x0001B000u

/* MP0 (PSP 14.0.x) & MP1 (SMU 14.0.x) bases (BAR5 dword offsets) */
#define RDNA4_MP0_BASE                0x00016000u
#define RDNA4_MP1_SEG1_BASE           0x00016200u

/* VCN 5.0 base (BAR5 dword offsets) */
#define RDNA4_VCN0_BASE               0x0001C000u

/* THM / SMUIO bases (BAR5 dword offsets) */
#define RDNA4_THM_BASE                0x00016800u
#define RDNA4_SMUIO_SEG1_BASE         0x00016A00u

/* ---- Hardware Invariant Traps & Fault Classification ---- */
typedef enum rdna4_trap_code {
    RDNA4_TRAP_NONE = 0,
    RDNA4_TRAP_POWER_GATED_MMIO,       /* MMIO to power-gated DOMAIN0..3 or DSC domain */
    RDNA4_TRAP_HAZARD_REG,             /* Access to ODM_MEM_PWR_CTRL2 (0x52ef) */
    RDNA4_TRAP_DET_BUDGET_OVERFLOW,    /* COMPBUF + sum(DET0..3) > 21 segments or overlap */
    RDNA4_TRAP_HUBP_ALIASING,          /* Cross-head HUBP surface address/pitch aliasing */
    RDNA4_TRAP_LOCK_LEAK,              /* Leaked SURFACE_UPDATE_LOCK or OTG_MASTER_UPDATE_LOCK */
    RDNA4_TRAP_FAMS2_VRR_CONFLICT,     /* FAMS2 armed simultaneously with hardware VRR */
    RDNA4_TRAP_UNTRAINED_STREAM_EN,    /* Stream enabled on untrained/disconnected link */
    RDNA4_TRAP_OGAM_ACTIVE_BANK_WRITE, /* Host write into live scanning MPCC_OGAM LUT bank */
    RDNA4_TRAP_IOMMU_UNMAPPED,         /* Unmapped IOVA DMA read or write */
    RDNA4_TRAP_IOMMU_UAF,              /* Post-unmap DMA use-after-free */
    RDNA4_TRAP_IOMMU_PERM,             /* IOMMU read/write permission violation */
    RDNA4_TRAP_IOMMU_CROSS_DOMAIN,     /* Cross-domain access (e.g. Func1 accessing Func0 IOVA) */
    RDNA4_TRAP_VM_PAGE_FAULT,          /* GPUVM page-table walk fault (invalid PTE/perm) */
    RDNA4_TRAP_VM_DCC_SYSMEM,          /* PTE.DCC (bit 58) set on non-VRAM/SYSTEM memory */
    RDNA4_TRAP_VM_DCC_OOB,             /* PTE.DCC (bit 58) target outside VRAM boundary */
    RDNA4_TRAP_GFXOFF_MMIO,            /* GC register access while GFXOFF is entered */
    RDNA4_TRAP_DTBCLK_UNCLOCKED,       /* DTBCLK_P enabled on unclocked DTBCLK0 (src=2) */
    RDNA4_TRAP_HPO_CLOCK_ORDER,        /* HPO HDMI FRL clock/PHY/SOCCLK sequencing violation */
    RDNA4_TRAP_DSC_ODM_MISMATCH,       /* 2:1 ODM DSC PIC_WIDTH != OPTC_SEGMENT_WIDTH */
    RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH, /* HPO HDMI FRL TB/FIFO/VSYNC/CVTEM format mismatch */
    RDNA4_TRAP_ODM_OGAM_ASYMMETRY,     /* 2:1 ODM partner pipes diverged on MPCC_OGAM mode/bank */
    RDNA4_TRAP_MCACHE_COLLISION,       /* Independent active DCC heads share an MCACHE ID */
    RDNA4_TRAP_HPO_FRL_BUDGET,         /* Single HPO_HDMI0 FRL encoder claimed by >1 port */
    RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION, /* FAMS2 stream mask mismatches lit OTGs or OTG mutated while armed */
    RDNA4_TRAP_BACO_PRECONDITION,      /* ENTER_BACO / ARM_D3 attempted with active DCN/HDAU/VCN/MES/FAMS2 */
    RDNA4_TRAP_BACO_MMIO,              /* Non-MP1 BAR5 MMIO or BAR2 doorbell attempted while in BACO */
    RDNA4_TRAP_COUNT
} rdna4_trap_code_t;

typedef struct rdna4_trap_record {
    rdna4_trap_code_t code;
    bool              fatal;
    uint32_t          domain_or_pipe; /* IOMMU domain, VMID, or DCN pipe */
    uint64_t          address;        /* Offending BAR5 dword, GPU VA, or IOVA */
    uint32_t          detail;         /* Extra context (width, flags, reg value) */
    char              origin[32];     /* Subsystem/engine tag */
    char              message[128];   /* Human-readable invariant diagnosis */
} rdna4_trap_record_t;

#define RDNA4_TRAP_LOG_CAPACITY 64u

typedef struct rdna4_trap_log {
    rdna4_trap_record_t entries[RDNA4_TRAP_LOG_CAPACITY];
    uint32_t            count;
    uint32_t            total_recorded;
    bool                strict_fatal_latched;
} rdna4_trap_log_t;

static inline void rdna4_trap_log_reset(rdna4_trap_log_t *log) {
    if (!log) return;
    log->count = 0u;
    log->total_recorded = 0u;
    log->strict_fatal_latched = false;
}

void rdna4_trap_record_push(rdna4_trap_log_t *log,
                            rdna4_trap_code_t code,
                            bool fatal,
                            uint32_t domain_or_pipe,
                            uint64_t address,
                            uint32_t detail,
                            const char *origin,
                            const char *message);

uint32_t rdna4_trap_count_code(const rdna4_trap_log_t *log, rdna4_trap_code_t code);
const char *rdna4_trap_code_name(rdna4_trap_code_t code);

/* ---- External DMA / Interrupt Callbacks (QEMU AddressSpace or Host CI) ---- */
typedef struct rdna4_host_dma_ops {
    void *ctx;
    /* Optional external physical DMA hook (e.g. QEMU pci_dma_rw).
     * When NULL, the built-in strict IOMMU backing table handles DMA directly.
     */
    bool (*dma_read)(void *ctx, uint32_t domain_id, uint64_t iova, void *dst, size_t len);
    bool (*dma_write)(void *ctx, uint32_t domain_id, uint64_t iova, const void *src, size_t len);
    void (*raise_irq)(void *ctx, uint32_t func, uint32_t vector, uint32_t src_id);
} rdna4_host_dma_ops_t;

/* ---- Interrupt Sources ---- */
#define RDNA4_IRQ_SRC_VBLANK_BASE     0x01u
#define RDNA4_IRQ_SRC_HPD             0x09u
#define RDNA4_IRQ_SRC_MES_FENCE       0x20u
#define RDNA4_IRQ_SRC_VM_FAULT        0x30u
#define RDNA4_IRQ_SRC_HDA_STREAM      0x40u

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RDNA4_EMU_TYPES_H */
