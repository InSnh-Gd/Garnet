/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_vcn5_hdau.h: VCN 5.0 ring stub + companion PCI Function 1 GarnetHDAU
 * (1002:ab40) HD Audio controller with independent IOMMU domain isolation.
 */
#ifndef GARNET_RDNA4_VCN5_HDAU_H
#define GARNET_RDNA4_VCN5_HDAU_H

#include "rdna4_emu_types.h"
#include "rdna4_gmc_iommu.h"
#include "rdna4_psp_smu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- VCN 5.0 Register Offsets (relative to RDNA4_VCN0_BASE = 0x1C000) ---- */
#define RDNA4_VCN_RB_BASE_LO          0x0010u
#define RDNA4_VCN_RB_BASE_HI          0x0011u
#define RDNA4_VCN_RB_SIZE             0x0012u
#define RDNA4_VCN_RB_RPTR             0x0013u
#define RDNA4_VCN_RB_WPTR             0x0014u
#define RDNA4_VCN_FENCE_LO            0x0018u
#define RDNA4_VCN_FENCE_HI            0x0019u
#define RDNA4_VCN_FENCE_VAL           0x001Au
#define RDNA4_VCN_STATUS              0x0020u

/* ---- Intel HDA Register Offsets (PCI Func 1 GarnetHDAU BAR0, byte offsets) ---- */
#define RDNA4_HDA_REG_GCAP            0x0000u
#define RDNA4_HDA_REG_GCTL            0x0008u
#define RDNA4_HDA_REG_STATESTS        0x000Eu
#define RDNA4_HDA_REG_INTCTL          0x0020u
#define RDNA4_HDA_REG_INTSTS          0x0024u
#define RDNA4_HDA_REG_CORBLBASE       0x0040u
#define RDNA4_HDA_REG_CORBUBASE       0x0044u
#define RDNA4_HDA_REG_CORBWP          0x0048u
#define RDNA4_HDA_REG_CORBRP          0x004Au
#define RDNA4_HDA_REG_CORBCTL         0x004Cu
#define RDNA4_HDA_REG_RIRBLBASE       0x0050u
#define RDNA4_HDA_REG_RIRBUBASE       0x0054u
#define RDNA4_HDA_REG_RIRBWP          0x0058u
#define RDNA4_HDA_REG_RIRBCTL         0x005Cu
/* Output Stream 0 Descriptor (0x80) */
#define RDNA4_HDA_REG_SD0_CTL         0x0080u /* bit 0=SRST, bit 1=RUN */
#define RDNA4_HDA_REG_SD0_LPIB        0x0084u
#define RDNA4_HDA_REG_SD0_CBL         0x0088u
#define RDNA4_HDA_REG_SD0_LVI         0x008Cu
#define RDNA4_HDA_REG_SD0_FMT         0x0092u
#define RDNA4_HDA_REG_SD0_BDPL        0x0098u
#define RDNA4_HDA_REG_SD0_BDPU        0x009Cu

#define RDNA4_HDA_PCI_CFG_SIZE        256u
#define RDNA4_HDA_PM_CAP_OFF          0x50u

typedef struct rdna4_vcn5_state {
    uint64_t rb_base_mc;
    uint32_t rb_size_dwords;
    uint32_t rb_rptr;
    uint32_t rb_wptr;
    uint64_t fence_mc;
    uint32_t fence_val;
    uint32_t jobs_completed;
} rdna4_vcn5_state_t;

typedef struct rdna4_hdau_state {
    uint8_t  pci_cfg[RDNA4_HDA_PCI_CFG_SIZE];
    uint8_t  pm_state;        /* 0=D0, 3=D3hot, 4=D3cold */
    uint32_t iommu_domain_id; /* Strictly RDNA4_IOMMU_DOMAIN_HDAU (1), independent of GPU (0) */

    uint32_t gctl;
    uint16_t statests;
    uint32_t intctl;
    uint32_t intsts;
    uint64_t corb_base;
    uint16_t corb_wp;
    uint16_t corb_rp;
    uint8_t  corb_ctl;
    uint64_t rirb_base;
    uint16_t rirb_wp;
    uint8_t  rirb_ctl;

    uint32_t sd0_ctl;
    uint32_t sd0_lpib;
    uint32_t sd0_cbl;
    uint16_t sd0_lvi;
    uint16_t sd0_fmt;
    uint64_t sd0_bdl_iova;

    uint32_t dma_bdl_reads;
    uint32_t dma_pcm_bytes_read;
    uint32_t last_pcm_checksum;
} rdna4_hdau_state_t;

typedef struct rdna4_vcn5_hdau_ctx {
    rdna4_gmc_iommu_ctx_t *gmc;
    rdna4_psp_smu_ctx_t   *psp_smu;
    rdna4_trap_log_t      *traps;
    rdna4_vcn5_state_t     vcn;
    rdna4_hdau_state_t     hdau;
} rdna4_vcn5_hdau_ctx_t;

void rdna4_vcn5_hdau_init(rdna4_vcn5_hdau_ctx_t *ctx,
                          rdna4_gmc_iommu_ctx_t *gmc,
                          rdna4_psp_smu_ctx_t *psp_smu,
                          rdna4_trap_log_t *traps);
void rdna4_vcn5_hdau_reset(rdna4_vcn5_hdau_ctx_t *ctx);

/* VCN 5.0 MMIO (Function 0 BAR5) */
bool rdna4_vcn5_mmio_read(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val);
bool rdna4_vcn5_mmio_write(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t reg_dw, uint32_t val);

/* GarnetHDAU PCI Function 1 (1002:ab40) Config & MMIO */
uint32_t rdna4_hdau_pci_cfg_read(const rdna4_vcn5_hdau_ctx_t *ctx, uint32_t offset, uint32_t size);
void     rdna4_hdau_pci_cfg_write(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t offset, uint32_t size, uint32_t val);
uint32_t rdna4_hdau_mmio_read(const rdna4_vcn5_hdau_ctx_t *ctx, uint32_t byte_off, uint32_t size);
void     rdna4_hdau_mmio_write(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t byte_off, uint32_t size, uint32_t val);

/* Advance active HDA output stream by one audio period via Func 1's independent IOMMU domain */
bool     rdna4_hdau_step_dma(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t period_bytes);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RDNA4_VCN5_HDAU_H */
