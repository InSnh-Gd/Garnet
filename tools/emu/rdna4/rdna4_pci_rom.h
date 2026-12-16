/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_pci_rom.h: PCIe Extended Config Space, ReBAR / Small-BAR aperture
 * mapping, compact sparse VRAM backing store (modeling 16/32 GiB without
 * multi-gigabyte host allocation), and synthetic valid VBIOS/AtomBIOS ROM
 * image generator.
 */
#ifndef GARNET_RDNA4_PCI_ROM_H
#define GARNET_RDNA4_PCI_ROM_H

#include "rdna4_emu_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4_PCI_CFG_SIZE            4096u
#define RDNA4_VBIOS_ROM_SIZE          4096u
#define RDNA4_VRAM_PAGE_SIZE          4096u
#define RDNA4_VRAM_MAX_SPARSES        4096u /* Up to 16 MiB of touched 4 KiB pages per VM */

/* PCIe Extended Capability: Resizable BAR (Cap ID 0x0015) at config 0x200 */
#define RDNA4_PCI_ECAP_REBAR_OFF      0x200u
#define RDNA4_PCI_CAP_PM_OFF          0x050u
#define RDNA4_PCI_CAP_MSI_OFF         0x068u
#define RDNA4_PCI_CAP_PCIE_OFF        0x080u

typedef struct rdna4_vram_slot {
    bool     used;
    uint64_t page_index; /* vram_offset >> 12 */
    uint8_t *data;       /* 4096-byte page */
} rdna4_vram_slot_t;

typedef struct rdna4_pci_rom_state {
    const rdna4_sku_profile_t *sku;
    uint8_t                    cfg[RDNA4_PCI_CFG_SIZE];
    uint8_t                    rom[RDNA4_VBIOS_ROM_SIZE];
    size_t                     rom_size;

    uint64_t                   bar0_base_gpa;
    uint64_t                   bar2_base_gpa;
    uint64_t                   bar5_base_gpa;
    uint64_t                   bar0_active_size; /* Current ReBAR / Small-BAR window */
    uint8_t                    pm_state;         /* 0=D0, 3=D3hot, 4=D3cold */

    /* Sparse VRAM backing store (models full 16/32 GiB logical range cleanly) */
    uint64_t                   vram_total_bytes;
    uint64_t                   vram_mc_base;
    uint32_t                   vram_poison_pattern;
    bool                       vram_poisoned;
    uint32_t                   vram_page_count;
    rdna4_vram_slot_t          vram_slots[RDNA4_VRAM_MAX_SPARSES];

    /* MM_INDEX / MM_INDEX_HI / MM_DATA indirect VRAM window */
    uint32_t                   mm_index;
    uint32_t                   mm_index_hi;
    uint32_t                   driver_scratch[3];
} rdna4_pci_rom_state_t;

bool rdna4_pci_rom_init(rdna4_pci_rom_state_t *st, rdna4_sku_id_t sku);
void rdna4_pci_rom_destroy(rdna4_pci_rom_state_t *st);
void rdna4_pci_rom_reset(rdna4_pci_rom_state_t *st, bool evict_vram, uint32_t poison_pattern);

/* PCI Configuration Space access (1, 2, or 4 bytes) */
uint32_t rdna4_pci_cfg_read(const rdna4_pci_rom_state_t *st, uint32_t offset, uint32_t size);
void     rdna4_pci_cfg_write(rdna4_pci_rom_state_t *st, uint32_t offset, uint32_t size, uint32_t val);

/* ReBAR resize control (size_log2_mb: 8=256MiB, 14=16GiB, 15=32GiB) */
bool     rdna4_pci_set_bar0_size_log2_mb(rdna4_pci_rom_state_t *st, uint32_t size_log2_mb);

/* Direct VRAM access (internal GPU engines & DMA) */
bool     rdna4_vram_read(const rdna4_pci_rom_state_t *st, uint64_t vram_off, void *dst, size_t len);
bool     rdna4_vram_write(rdna4_pci_rom_state_t *st, uint64_t vram_off, const void *src, size_t len);

/* CPU BAR0 aperture access (strictly bounds-checked against bar0_active_size) */
bool     rdna4_bar0_read(const rdna4_pci_rom_state_t *st, uint64_t offset, void *dst, size_t len);
bool     rdna4_bar0_write(rdna4_pci_rom_state_t *st, uint64_t offset, const void *src, size_t len);

/* Indirect VRAM via MM_INDEX / MM_INDEX_HI / MM_DATA (works beyond Small-BAR!) */
bool     rdna4_pci_mmio_read(rdna4_pci_rom_state_t *st, uint32_t reg_dw, uint32_t *out_val);
bool     rdna4_pci_mmio_write(rdna4_pci_rom_state_t *st, uint32_t reg_dw, uint32_t val);

/* Synthetic valid VBIOS / AtomBIOS ROM access */
const uint8_t *rdna4_pci_get_rom(const rdna4_pci_rom_state_t *st, size_t *out_size);
bool           rdna4_pci_rom_checksum_ok(const uint8_t *rom, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RDNA4_PCI_ROM_H */
