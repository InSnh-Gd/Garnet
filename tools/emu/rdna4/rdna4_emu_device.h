/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_emu_device.h: Unified top-level virtual RDNA 4 GPU + companion
 * GarnetHDAU Function 1 instance dispatching BAR0/BAR2/BAR5 MMIO, PCI Config,
 * DMA/IOMMU, interrupts, frame ticks, and S3 D3cold -> D0 lifecycle cycles.
 */
#ifndef GARNET_RDNA4_EMU_DEVICE_H
#define GARNET_RDNA4_EMU_DEVICE_H

#include "rdna4_dcn4.h"
#include "rdna4_emu_types.h"
#include "rdna4_gmc_iommu.h"
#include "rdna4_mes_ring.h"
#include "rdna4_pci_rom.h"
#include "rdna4_psp_smu.h"
#include "rdna4_vcn5_hdau.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rdna4_emu_device {
    const rdna4_sku_profile_t *sku;
    rdna4_trap_log_t           traps;
    rdna4_host_dma_ops_t       host_ops;

    rdna4_pci_rom_state_t      pci;
    rdna4_psp_smu_ctx_t        psp_smu;
    rdna4_gmc_iommu_ctx_t      gmc;
    rdna4_mes_ring_ctx_t       mes;
    rdna4_dcn4_ctx_t           dcn;
    rdna4_vcn5_hdau_ctx_t      vcn_hdau;

    bool                       in_d3cold;
    uint32_t                   s3_cycle_count;
    uint64_t                   mmio_reads;
    uint64_t                   mmio_writes;
    uint64_t                   doorbell_writes;
} rdna4_emu_device_t;

/* Lifecycle */
bool rdna4_emu_init(rdna4_emu_device_t *dev, rdna4_sku_id_t sku,
                    const rdna4_host_dma_ops_t *host_ops);
void rdna4_emu_destroy(rdna4_emu_device_t *dev);
void rdna4_emu_reset(rdna4_emu_device_t *dev);

/* S3 D3cold -> D0 full register reset & VRAM eviction/loss simulation */
void rdna4_emu_s3_enter_d3cold(rdna4_emu_device_t *dev, bool evict_vram, uint32_t poison_pattern);
void rdna4_emu_s3_resume_d0(rdna4_emu_device_t *dev);

/* PCI Function 0 (GPU) BAR0/BAR2/BAR5 & Config Space */
uint32_t rdna4_emu_pci_cfg_read(const rdna4_emu_device_t *dev, uint32_t func, uint32_t off, uint32_t size);
void     rdna4_emu_pci_cfg_write(rdna4_emu_device_t *dev, uint32_t func, uint32_t off, uint32_t size, uint32_t val);

bool     rdna4_emu_bar0_read(const rdna4_emu_device_t *dev, uint64_t off, void *dst, size_t len);
bool     rdna4_emu_bar0_write(rdna4_emu_device_t *dev, uint64_t off, const void *src, size_t len);

bool     rdna4_emu_bar2_write(rdna4_emu_device_t *dev, uint64_t off, uint64_t val);

uint32_t rdna4_emu_mmio_read32(rdna4_emu_device_t *dev, uint32_t reg_dw);
void     rdna4_emu_mmio_write32(rdna4_emu_device_t *dev, uint32_t reg_dw, uint32_t val);

/* Byte-addressed BAR5 MMIO helpers (for QEMU MemoryRegionOps) */
uint64_t rdna4_emu_bar5_read(rdna4_emu_device_t *dev, uint64_t byte_off, unsigned size);
void     rdna4_emu_bar5_write(rdna4_emu_device_t *dev, uint64_t byte_off, uint64_t val, unsigned size);

/* PCI Function 1 (GarnetHDAU) BAR0 MMIO helpers */
uint64_t rdna4_emu_hdau_bar0_read(const rdna4_emu_device_t *dev, uint64_t byte_off, unsigned size);
void     rdna4_emu_hdau_bar0_write(rdna4_emu_device_t *dev, uint64_t byte_off, uint64_t val, unsigned size);

/* Advance one display frame tick */
void     rdna4_emu_tick_frame(rdna4_emu_device_t *dev);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RDNA4_EMU_DEVICE_H */
