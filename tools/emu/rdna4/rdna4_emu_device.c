/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_emu_device.c: Unified top-level virtual RDNA 4 GPU + GarnetHDAU Func 1
 * dispatcher and S3 D3cold -> D0 lifecycle coordinator.
 */
#include "rdna4_emu_device.h"

#include <string.h>

bool rdna4_emu_init(rdna4_emu_device_t *dev, rdna4_sku_id_t sku_id,
                    const rdna4_host_dma_ops_t *host_ops) {
    if (!dev) return false;
    memset(dev, 0, sizeof(*dev));

    const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(sku_id);
    if (!sku) return false;
    dev->sku = sku;
    if (host_ops) {
        dev->host_ops = *host_ops;
    }

    if (!rdna4_pci_rom_init(&dev->pci, sku_id)) {
        return false;
    }
    rdna4_psp_smu_init(&dev->psp_smu, sku, &dev->pci, &dev->traps);
    rdna4_gmc_iommu_init(&dev->gmc, sku, &dev->pci, &dev->traps, host_ops);
    rdna4_mes_ring_init(&dev->mes, &dev->gmc, &dev->psp_smu, &dev->traps);
    rdna4_dcn4_init(&dev->dcn, sku, &dev->psp_smu, &dev->traps, host_ops);
    rdna4_dcn4_bind_gmc(&dev->dcn, &dev->gmc);
    rdna4_vcn5_hdau_init(&dev->vcn_hdau, &dev->gmc, &dev->psp_smu, &dev->traps);
    return true;
}

void rdna4_emu_destroy(rdna4_emu_device_t *dev) {
    if (!dev) return;
    rdna4_pci_rom_destroy(&dev->pci);
}

void rdna4_emu_reset(rdna4_emu_device_t *dev) {
    if (!dev) return;
    dev->in_d3cold = false;
    rdna4_pci_rom_reset(&dev->pci, false, 0u);
    rdna4_psp_smu_reset(&dev->psp_smu);
    rdna4_gmc_iommu_reset(&dev->gmc, false);
    rdna4_mes_ring_reset(&dev->mes);
    rdna4_dcn4_reset(&dev->dcn, true);
    rdna4_vcn5_hdau_reset(&dev->vcn_hdau);
}

void rdna4_emu_s3_enter_d3cold(rdna4_emu_device_t *dev, bool evict_vram, uint32_t poison_pattern) {
    if (!dev) return;
    dev->in_d3cold = true;
    dev->pci.pm_state = 4u; /* D3cold */
    dev->vcn_hdau.hdau.pm_state = 4u;
    /* Wipe all volatile register state and optionally evict/poison VRAM */
    rdna4_pci_rom_reset(&dev->pci, evict_vram, poison_pattern);
    dev->pci.pm_state = 4u;
    rdna4_psp_smu_reset(&dev->psp_smu);
    dev->psp_smu.smu.online = false;
    dev->psp_smu.psp.ifwi_ready = false;
    rdna4_gmc_iommu_reset(&dev->gmc, false);
    rdna4_mes_ring_reset(&dev->mes);
    rdna4_dcn4_reset(&dev->dcn, true);
    rdna4_vcn5_hdau_reset(&dev->vcn_hdau);
    dev->vcn_hdau.hdau.pm_state = 4u;
}

void rdna4_emu_s3_resume_d0(rdna4_emu_device_t *dev) {
    if (!dev) return;
    dev->in_d3cold = false;
    dev->s3_cycle_count++;
    dev->pci.pm_state = 0u; /* D0 */
    dev->vcn_hdau.hdau.pm_state = 0u;
    /* Power returns cleanly in cold-reset state: IFWI ready, SMU online, DCN at POR defaults */
    rdna4_psp_smu_reset(&dev->psp_smu);
    rdna4_gmc_iommu_reset(&dev->gmc, false);
    rdna4_mes_ring_reset(&dev->mes);
    rdna4_dcn4_reset(&dev->dcn, true);
    rdna4_vcn5_hdau_reset(&dev->vcn_hdau);
}

uint32_t rdna4_emu_pci_cfg_read(const rdna4_emu_device_t *dev, uint32_t func, uint32_t off, uint32_t size) {
    if (!dev || dev->in_d3cold) return 0xFFFFFFFFu;
    if (func == 0u) return rdna4_pci_cfg_read(&dev->pci, off, size);
    if (func == 1u) return rdna4_hdau_pci_cfg_read(&dev->vcn_hdau, off, size);
    return 0xFFFFFFFFu;
}

void rdna4_emu_pci_cfg_write(rdna4_emu_device_t *dev, uint32_t func, uint32_t off, uint32_t size, uint32_t val) {
    if (!dev || dev->in_d3cold) return;
    if (func == 0u) rdna4_pci_cfg_write(&dev->pci, off, size, val);
    else if (func == 1u) rdna4_hdau_pci_cfg_write(&dev->vcn_hdau, off, size, val);
}

bool rdna4_emu_bar0_read(const rdna4_emu_device_t *dev, uint64_t off, void *dst, size_t len) {
    if (!dev || dev->in_d3cold) {
        if (dst && len > 0u) memset(dst, 0xFF, len);
        return false;
    }
    return rdna4_bar0_read(&dev->pci, off, dst, len);
}

bool rdna4_emu_bar0_write(rdna4_emu_device_t *dev, uint64_t off, const void *src, size_t len) {
    if (!dev || dev->in_d3cold) return false;
    return rdna4_bar0_write(&dev->pci, off, src, len);
}

bool rdna4_emu_bar2_write(rdna4_emu_device_t *dev, uint64_t off, uint64_t val) {
    if (!dev || dev->in_d3cold) return false;
    dev->doorbell_writes++;
    return rdna4_mes_ring_doorbell(&dev->mes, off, val);
}

uint32_t rdna4_emu_mmio_read32(rdna4_emu_device_t *dev, uint32_t reg_dw) {
    if (!dev || dev->in_d3cold) return 0xFFFFFFFFu;
    dev->mmio_reads++;
    uint32_t val = 0u;
    if (rdna4_pci_mmio_read(&dev->pci, reg_dw, &val)) return val;
    if (rdna4_dcn4_mmio_read(&dev->dcn, reg_dw, &val)) return val;
    if (rdna4_psp_smu_mmio_read(&dev->psp_smu, reg_dw, &val)) return val;
    if (rdna4_gmc_mmio_read(&dev->gmc, reg_dw, &val)) return val;
    if (rdna4_mes_mmio_read(&dev->mes, reg_dw, &val)) return val;
    if (rdna4_vcn5_mmio_read(&dev->vcn_hdau, reg_dw, &val)) return val;
    return 0u;
}

void rdna4_emu_mmio_write32(rdna4_emu_device_t *dev, uint32_t reg_dw, uint32_t val) {
    if (!dev || dev->in_d3cold) return;
    dev->mmio_writes++;
    if (rdna4_pci_mmio_write(&dev->pci, reg_dw, val)) return;
    if (rdna4_dcn4_mmio_write(&dev->dcn, reg_dw, val)) return;
    if (rdna4_psp_smu_mmio_write(&dev->psp_smu, reg_dw, val)) return;
    if (rdna4_gmc_mmio_write(&dev->gmc, reg_dw, val)) return;
    if (rdna4_mes_mmio_write(&dev->mes, reg_dw, val)) return;
    if (rdna4_vcn5_mmio_write(&dev->vcn_hdau, reg_dw, val)) return;
}

uint64_t rdna4_emu_bar5_read(rdna4_emu_device_t *dev, uint64_t byte_off, unsigned size) {
    if (!dev || size == 0u || byte_off >= RDNA4_BAR5_MMIO_BYTES) return 0xFFFFFFFFu;
    const uint32_t reg_dw = (uint32_t)(byte_off >> 2);
    const uint32_t raw = rdna4_emu_mmio_read32(dev, reg_dw);
    if (size == 4u) return raw;
    const unsigned shift = (unsigned)((byte_off & 3u) * 8u);
    const uint32_t mask = (size == 1u) ? 0xFFu : ((size == 2u) ? 0xFFFFu : 0xFFFFFFFFu);
    return (raw >> shift) & mask;
}

void rdna4_emu_bar5_write(rdna4_emu_device_t *dev, uint64_t byte_off, uint64_t val, unsigned size) {
    if (!dev || size == 0u || byte_off >= RDNA4_BAR5_MMIO_BYTES) return;
    const uint32_t reg_dw = (uint32_t)(byte_off >> 2);
    if (size == 4u) {
        rdna4_emu_mmio_write32(dev, reg_dw, (uint32_t)val);
    } else {
        const uint32_t cur = rdna4_emu_mmio_read32(dev, reg_dw);
        const unsigned shift = (unsigned)((byte_off & 3u) * 8u);
        const uint32_t mask = ((size == 1u) ? 0xFFu : 0xFFFFu) << shift;
        const uint32_t next = (cur & ~mask) | (((uint32_t)val << shift) & mask);
        rdna4_emu_mmio_write32(dev, reg_dw, next);
    }
}

uint64_t rdna4_emu_hdau_bar0_read(const rdna4_emu_device_t *dev, uint64_t byte_off, unsigned size) {
    if (!dev || dev->in_d3cold) return 0xFFFFFFFFu;
    return rdna4_hdau_mmio_read(&dev->vcn_hdau, (uint32_t)byte_off, size);
}

void rdna4_emu_hdau_bar0_write(rdna4_emu_device_t *dev, uint64_t byte_off, uint64_t val, unsigned size) {
    if (!dev || dev->in_d3cold) return;
    rdna4_hdau_mmio_write(&dev->vcn_hdau, (uint32_t)byte_off, size, (uint32_t)val);
}

void rdna4_emu_tick_frame(rdna4_emu_device_t *dev) {
    if (!dev || dev->in_d3cold) return;
    rdna4_dcn4_tick_frame(&dev->dcn);
}
