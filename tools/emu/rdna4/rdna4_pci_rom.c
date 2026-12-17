/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_pci_rom.c: SKU descriptors, trap log helpers, PCIe Config Space
 * (including ReBAR capability), sparse 16/32 GiB VRAM backing store, and
 * clean-room synthetic VBIOS / AtomBIOS DisplayObjectInfo v1.5 ROM builder.
 */
#include "rdna4_pci_rom.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- SKU Profile Table ---- */
static const rdna4_sku_profile_t g_sku_profiles[RDNA4_SKU_COUNT] = {
    [RDNA4_SKU_NAVI44_FULL_BAR] = {
        .id = RDNA4_SKU_NAVI44_FULL_BAR,
        .name = "navi44-16g-fullbar",
        .vendor_id = RDNA4_PCI_VENDOR_AMD,
        .device_id = RDNA4_PCI_DEV_NAVI44,
        .rev_id = RDNA4_PCI_REV_C0,
        .subsys_vendor_id = 0x1DA2u,
        .subsys_device_id = 0xE470u,
        .is_navi48 = false,
        .small_bar = false,
        .vram_total_bytes = 16ULL << 30,
        .bar0_visible_bytes = 16ULL << 30,
        .bar2_doorbell_bytes = RDNA4_BAR2_DOORBELL_BYTES,
        .bar5_mmio_bytes = RDNA4_BAR5_MMIO_BYTES,
        .umc_channels = 16u,
        .mall_mib = 32u,
        .num_se = 2u,
        .num_cu_total = 32u,
        .gc_major = 12u, .gc_minor = 0u, .gc_rev = 0u,
        .mp0_major = 14u, .mp0_minor = 0u, .mp0_rev = 2u,
        .mp1_major = 14u, .mp1_minor = 0u, .mp1_rev = 2u,
        .smu_driver_if_ver = 0x31u,
        .default_ppt_watts = 160u,
        .od_ppt_min_pct = -30,
        .od_ppt_max_pct = 10,
        .dcn_num_pipes = 4u,
        .dcn_crb_segments = 21u,
        .dp_port_count = 1u,
        .hdmi_port_count = 2u,
    },
    [RDNA4_SKU_NAVI44_SMALL_BAR] = {
        .id = RDNA4_SKU_NAVI44_SMALL_BAR,
        .name = "navi44-16g-smallbar",
        .vendor_id = RDNA4_PCI_VENDOR_AMD,
        .device_id = RDNA4_PCI_DEV_NAVI44,
        .rev_id = RDNA4_PCI_REV_C0,
        .subsys_vendor_id = 0x1DA2u,
        .subsys_device_id = 0xE470u,
        .is_navi48 = false,
        .small_bar = true,
        .vram_total_bytes = 16ULL << 30,
        .bar0_visible_bytes = 256ULL << 20,
        .bar2_doorbell_bytes = RDNA4_BAR2_DOORBELL_BYTES,
        .bar5_mmio_bytes = RDNA4_BAR5_MMIO_BYTES,
        .umc_channels = 16u,
        .mall_mib = 32u,
        .num_se = 2u,
        .num_cu_total = 32u,
        .gc_major = 12u, .gc_minor = 0u, .gc_rev = 0u,
        .mp0_major = 14u, .mp0_minor = 0u, .mp0_rev = 2u,
        .mp1_major = 14u, .mp1_minor = 0u, .mp1_rev = 2u,
        .smu_driver_if_ver = 0x31u,
        .default_ppt_watts = 160u,
        .od_ppt_min_pct = -30,
        .od_ppt_max_pct = 10,
        .dcn_num_pipes = 4u,
        .dcn_crb_segments = 21u,
        .dp_port_count = 1u,
        .hdmi_port_count = 2u,
    },
    [RDNA4_SKU_NAVI48_16G_FULL_BAR] = {
        .id = RDNA4_SKU_NAVI48_16G_FULL_BAR,
        .name = "navi48-16g-fullbar",
        .vendor_id = RDNA4_PCI_VENDOR_AMD,
        .device_id = RDNA4_PCI_DEV_NAVI48_XT,
        .rev_id = RDNA4_PCI_REV_C0,
        .subsys_vendor_id = 0x1DA2u,
        .subsys_device_id = 0xE490u,
        .is_navi48 = true,
        .small_bar = false,
        .vram_total_bytes = 16ULL << 30,
        .bar0_visible_bytes = 16ULL << 30,
        .bar2_doorbell_bytes = RDNA4_BAR2_DOORBELL_BYTES,
        .bar5_mmio_bytes = RDNA4_BAR5_MMIO_BYTES,
        .umc_channels = 32u,
        .mall_mib = 64u,
        .num_se = 4u,
        .num_cu_total = 64u,
        .gc_major = 12u, .gc_minor = 0u, .gc_rev = 1u,
        .mp0_major = 14u, .mp0_minor = 0u, .mp0_rev = 3u,
        .mp1_major = 14u, .mp1_minor = 0u, .mp1_rev = 3u,
        .smu_driver_if_ver = 0x34u,
        .default_ppt_watts = 304u,
        .od_ppt_min_pct = -30,
        .od_ppt_max_pct = 10,
        .dcn_num_pipes = 4u,
        .dcn_crb_segments = 21u,
        .dp_port_count = 2u,
        .hdmi_port_count = 2u,
    },
    [RDNA4_SKU_NAVI48_16G_SMALL_BAR] = {
        .id = RDNA4_SKU_NAVI48_16G_SMALL_BAR,
        .name = "navi48-16g-smallbar",
        .vendor_id = RDNA4_PCI_VENDOR_AMD,
        .device_id = RDNA4_PCI_DEV_NAVI48_XT,
        .rev_id = RDNA4_PCI_REV_C0,
        .subsys_vendor_id = 0x1DA2u,
        .subsys_device_id = 0xE490u,
        .is_navi48 = true,
        .small_bar = true,
        .vram_total_bytes = 16ULL << 30,
        .bar0_visible_bytes = 256ULL << 20,
        .bar2_doorbell_bytes = RDNA4_BAR2_DOORBELL_BYTES,
        .bar5_mmio_bytes = RDNA4_BAR5_MMIO_BYTES,
        .umc_channels = 32u,
        .mall_mib = 64u,
        .num_se = 4u,
        .num_cu_total = 64u,
        .gc_major = 12u, .gc_minor = 0u, .gc_rev = 1u,
        .mp0_major = 14u, .mp0_minor = 0u, .mp0_rev = 3u,
        .mp1_major = 14u, .mp1_minor = 0u, .mp1_rev = 3u,
        .smu_driver_if_ver = 0x34u,
        .default_ppt_watts = 304u,
        .od_ppt_min_pct = -30,
        .od_ppt_max_pct = 10,
        .dcn_num_pipes = 4u,
        .dcn_crb_segments = 21u,
        .dp_port_count = 2u,
        .hdmi_port_count = 2u,
    },
    [RDNA4_SKU_NAVI48_32G_FULL_BAR] = {
        .id = RDNA4_SKU_NAVI48_32G_FULL_BAR,
        .name = "navi48-32g-fullbar",
        .vendor_id = RDNA4_PCI_VENDOR_AMD,
        .device_id = RDNA4_PCI_DEV_NAVI48_PRO,
        .rev_id = RDNA4_PCI_REV_C0,
        .subsys_vendor_id = 0x1002u,
        .subsys_device_id = 0x0E3Bu,
        .is_navi48 = true,
        .small_bar = false,
        .vram_total_bytes = 32ULL << 30,
        .bar0_visible_bytes = 32ULL << 30,
        .bar2_doorbell_bytes = RDNA4_BAR2_DOORBELL_BYTES,
        .bar5_mmio_bytes = RDNA4_BAR5_MMIO_BYTES,
        .umc_channels = 32u,
        .mall_mib = 64u,
        .num_se = 4u,
        .num_cu_total = 64u,
        .gc_major = 12u, .gc_minor = 0u, .gc_rev = 1u,
        .mp0_major = 14u, .mp0_minor = 0u, .mp0_rev = 3u,
        .mp1_major = 14u, .mp1_minor = 0u, .mp1_rev = 3u,
        .smu_driver_if_ver = 0x34u,
        .default_ppt_watts = 300u,
        .od_ppt_min_pct = -30,
        .od_ppt_max_pct = 10,
        .dcn_num_pipes = 4u,
        .dcn_crb_segments = 21u,
        .dp_port_count = 2u,
        .hdmi_port_count = 2u,
    },
    [RDNA4_SKU_NAVI48_32G_SMALL_BAR] = {
        .id = RDNA4_SKU_NAVI48_32G_SMALL_BAR,
        .name = "navi48-32g-smallbar",
        .vendor_id = RDNA4_PCI_VENDOR_AMD,
        .device_id = RDNA4_PCI_DEV_NAVI48_PRO,
        .rev_id = RDNA4_PCI_REV_C0,
        .subsys_vendor_id = 0x1002u,
        .subsys_device_id = 0x0E3Bu,
        .is_navi48 = true,
        .small_bar = true,
        .vram_total_bytes = 32ULL << 30,
        .bar0_visible_bytes = 256ULL << 20,
        .bar2_doorbell_bytes = RDNA4_BAR2_DOORBELL_BYTES,
        .bar5_mmio_bytes = RDNA4_BAR5_MMIO_BYTES,
        .umc_channels = 32u,
        .mall_mib = 64u,
        .num_se = 4u,
        .num_cu_total = 64u,
        .gc_major = 12u, .gc_minor = 0u, .gc_rev = 1u,
        .mp0_major = 14u, .mp0_minor = 0u, .mp0_rev = 3u,
        .mp1_major = 14u, .mp1_minor = 0u, .mp1_rev = 3u,
        .smu_driver_if_ver = 0x34u,
        .default_ppt_watts = 300u,
        .od_ppt_min_pct = -30,
        .od_ppt_max_pct = 10,
        .dcn_num_pipes = 4u,
        .dcn_crb_segments = 21u,
        .dp_port_count = 2u,
        .hdmi_port_count = 2u,
    },
};

const rdna4_sku_profile_t *rdna4_get_sku_profile(rdna4_sku_id_t sku) {
    if ((unsigned)sku >= (unsigned)RDNA4_SKU_COUNT) {
        return NULL;
    }
    return &g_sku_profiles[sku];
}

/* ---- Trap Log Implementation ---- */
void rdna4_trap_record_push(rdna4_trap_log_t *log,
                            rdna4_trap_code_t code,
                            bool fatal,
                            uint32_t domain_or_pipe,
                            uint64_t address,
                            uint32_t detail,
                            const char *origin,
                            const char *message) {
    if (!log) return;
    log->total_recorded++;
    if (fatal) {
        log->strict_fatal_latched = true;
    }
    if (log->count < RDNA4_TRAP_LOG_CAPACITY) {
        rdna4_trap_record_t *r = &log->entries[log->count++];
        memset(r, 0, sizeof(*r));
        r->code = code;
        r->fatal = fatal;
        r->domain_or_pipe = domain_or_pipe;
        r->address = address;
        r->detail = detail;
        if (origin) {
            snprintf(r->origin, sizeof(r->origin), "%s", origin);
        }
        if (message) {
            snprintf(r->message, sizeof(r->message), "%s", message);
        }
    }
}

uint32_t rdna4_trap_count_code(const rdna4_trap_log_t *log, rdna4_trap_code_t code) {
    if (!log) return 0u;
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < log->count; ++i) {
        if (log->entries[i].code == code) {
            hits++;
        }
    }
    return hits;
}

const char *rdna4_trap_code_name(rdna4_trap_code_t code) {
    switch (code) {
        case RDNA4_TRAP_NONE:                   return "none";
        case RDNA4_TRAP_POWER_GATED_MMIO:       return "power-gated-mmio";
        case RDNA4_TRAP_HAZARD_REG:             return "hazard-reg";
        case RDNA4_TRAP_DET_BUDGET_OVERFLOW:    return "det-budget-overflow";
        case RDNA4_TRAP_HUBP_ALIASING:          return "hubp-aliasing";
        case RDNA4_TRAP_LOCK_LEAK:              return "lock-leak";
        case RDNA4_TRAP_FAMS2_VRR_CONFLICT:     return "fams2-vrr-conflict";
        case RDNA4_TRAP_UNTRAINED_STREAM_EN:    return "untrained-stream-enable";
        case RDNA4_TRAP_OGAM_ACTIVE_BANK_WRITE: return "ogam-active-bank-write";
        case RDNA4_TRAP_IOMMU_UNMAPPED:         return "iommu-unmapped";
        case RDNA4_TRAP_IOMMU_UAF:              return "iommu-uaf";
        case RDNA4_TRAP_IOMMU_PERM:             return "iommu-perm";
        case RDNA4_TRAP_IOMMU_CROSS_DOMAIN:     return "iommu-cross-domain";
        case RDNA4_TRAP_VM_PAGE_FAULT:          return "vm-page-fault";
        case RDNA4_TRAP_VM_DCC_SYSMEM:          return "vm-dcc-sysmem";
        case RDNA4_TRAP_VM_DCC_OOB:             return "vm-dcc-oob";
        case RDNA4_TRAP_GFXOFF_MMIO:            return "gfxoff-mmio";
        case RDNA4_TRAP_DTBCLK_UNCLOCKED:       return "dtbclk-unclocked";
        case RDNA4_TRAP_HPO_CLOCK_ORDER:        return "hpo-clock-order";
        case RDNA4_TRAP_DSC_ODM_MISMATCH:       return "dsc-odm-mismatch";
        case RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH: return "hdmi-frl-format-mismatch";
        case RDNA4_TRAP_ODM_OGAM_ASYMMETRY:     return "odm-ogam-asymmetry";
        case RDNA4_TRAP_MCACHE_COLLISION:       return "mcache-collision";
        case RDNA4_TRAP_HPO_FRL_BUDGET:         return "hpo-frl-budget";
        case RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION: return "fams2-topology-violation";
        case RDNA4_TRAP_BACO_PRECONDITION:      return "baco-precondition";
        case RDNA4_TRAP_BACO_MMIO:              return "baco-mmio";
        default:                                return "unknown";
    }
}

/* ---- Little-endian byte helpers ---- */
static inline void wr_le16(uint8_t *p, size_t off, uint16_t v) {
    p[off]     = (uint8_t)(v & 0xFFu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_le32(uint8_t *p, size_t off, uint32_t v) {
    wr_le16(p, off, (uint16_t)(v & 0xFFFFu));
    wr_le16(p, off + 2u, (uint16_t)((v >> 16) & 0xFFFFu));
}

static inline uint32_t rd_le32(const uint8_t *p, size_t off) {
    return (uint32_t)p[off] |
           ((uint32_t)p[off + 1u] << 8) |
           ((uint32_t)p[off + 2u] << 16) |
           ((uint32_t)p[off + 3u] << 24);
}

/* ---- Synthetic AtomBIOS / VBIOS ROM Builder ----
 * Matches Garnet's dcn41_atom_pure.h & vbios_rom.cpp expectations:
 *  - PCI Option ROM signature 0xAA55 + PCIR header with SKU DID
 *  - atom_rom_header_v2_3 ("ATOM") + Master Data Table v2.1
 *  - gpio_pin_lut v2.1 (4 DDC + 4 HPD entries matching DCN 4.01 GPIO abs regs)
 *  - DisplayObjectInfo v1.5 (Navi 48: 2xDP + 2xHDMI; Navi 44: 1xDP + 2xHDMI)
 *  - Valid zero-sum 8-bit Option ROM checksum
 */
static void build_synthetic_vbios_rom(rdna4_pci_rom_state_t *st) {
    uint8_t *rom = st->rom;
    const rdna4_sku_profile_t *sku = st->sku;
    memset(rom, 0, RDNA4_VBIOS_ROM_SIZE);
    st->rom_size = RDNA4_VBIOS_ROM_SIZE;

    /* PCI Option ROM header */
    wr_le16(rom, 0x00u, 0xAA55u);
    rom[0x02u] = (uint8_t)(RDNA4_VBIOS_ROM_SIZE / 512u); /* 8 x 512B = 4096B */
    wr_le16(rom, 0x18u, 0x00A0u); /* PCIR offset */
    wr_le16(rom, 0x48u, 0x0060u); /* AtomBIOS ROM header offset */

    /* atom_rom_header_v2_3 at 0x60 */
    wr_le16(rom, 0x60u, 0x002Cu); /* structure_size */
    rom[0x62u] = 2u;              /* format_revision */
    rom[0x63u] = 3u;              /* content_revision */
    wr_le32(rom, 0x64u, 0x4D4F5441u); /* "ATOM" */
    wr_le16(rom, 0x78u, sku->subsys_vendor_id);
    wr_le16(rom, 0x7Au, sku->subsys_device_id);
    wr_le16(rom, 0x7Cu, 0x00A0u); /* pci_info_offset */
    wr_le16(rom, 0x80u, 0x00C0u); /* masterdatatable_offset */

    /* PCIR structure at 0xA0 */
    wr_le32(rom, 0xA0u, 0x52494350u); /* "PCIR" */
    wr_le16(rom, 0xA4u, sku->vendor_id);
    wr_le16(rom, 0xA6u, sku->device_id);
    wr_le16(rom, 0xAAu, 0x0018u);     /* PCIR length */
    rom[0xACu] = 0x03u;               /* PCIR rev 3 */
    rom[0xAFu] = 0x03u;               /* Display controller class */
    wr_le16(rom, 0xB0u, (uint16_t)(RDNA4_VBIOS_ROM_SIZE / 512u));
    rom[0xB5u] = 0x80u;               /* Last image indicator */

    /* Master Data Table v2.1 at 0xC0 */
    wr_le16(rom, 0xC0u, 0x004Au);
    rom[0xC2u] = 2u;
    rom[0xC3u] = 1u;
    /* Slot 4: firmwareinfo (0x180), Slot 12: gpio_pin_lut (0x200),
     * Slot 22: displayobjectinfo (0x300), +0x34: umc_info v4.0 (0x500), +0x3a: dce_info v4.5 (0x580) */
    wr_le16(rom, 0xC0u + 4u + 4u * 2u,  0x0180u);
    wr_le16(rom, 0xC0u + 4u + 12u * 2u, 0x0200u);
    wr_le16(rom, 0xC0u + 4u + 22u * 2u, 0x0300u);
    wr_le16(rom, 0xC0u + 0x34u,         0x0500u); /* atom_umc_info_v4_0 */
    wr_le16(rom, 0xC0u + 0x3Au,         0x0580u); /* atom_dce_info_v4_5 */

    /* Minimal firmwareinfo v3.4 at 0x180 */
    wr_le16(rom, 0x180u, 0x0040u);
    rom[0x182u] = 3u;
    rom[0x183u] = 4u;
    wr_le32(rom, 0x184u, 0x00010400u); /* firmware_revision */
    wr_le32(rom, 0x188u, 100000u);     /* ref_clk_khz = 100 MHz */

    /* atom_umc_info_v4_0 at 0x500 (size 0x54, format=4, content=0) */
    wr_le16(rom, 0x500u, 0x0054u);
    rom[0x502u] = 4u;
    rom[0x503u] = 0u;
    rom[0x500u + 0x1Au] = 0x70u; /* GDDR6 marker */
    rom[0x500u + 0x40u] = (uint8_t)sku->umc_channels;
    rom[0x500u + 0x41u] = 4u;    /* 16-bit channel width (2^4 / 8 = 2 bytes) */

    /* atom_dce_info_v4_5 at 0x580 (size 0x44, format=4, content=5) */
    wr_le16(rom, 0x580u, 0x0044u);
    rom[0x582u] = 4u;
    rom[0x583u] = 5u;
    wr_le16(rom, 0x580u + 0x0Cu, 10000u); /* crystal = 10000 * 10 kHz = 100 MHz */
    wr_le32(rom, 0x580u + 0x38u, 2500u);  /* dramClockChange100Ns */
    wr_le32(rom, 0x580u + 0x3Cu, 120u);   /* stutterExit100Ns */
    wr_le32(rom, 0x580u + 0x40u, 180u);   /* stutterEnterExit100Ns */

    /* gpio_pin_lut v2.1 at 0x200: 4 DDC + 4 HPD entries = 68 bytes */
    wr_le16(rom, 0x200u, 68u);
    rom[0x202u] = 2u;
    rom[0x203u] = 1u;
    const uint32_t kDcn41GpioDdc1AAbs = 0x00005D91u;
    const uint32_t kDcn41GpioHpdAAbs  = 0x00005DB5u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const size_t e = 0x204u + i * 8u;
        wr_le32(rom, e, kDcn41GpioDdc1AAbs + i * 4u);
        rom[e + 4u] = 0u;
        rom[e + 5u] = 0u;
        rom[e + 6u] = (uint8_t)(0x90u + i);
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        const size_t e = 0x204u + (4u + i) * 8u;
        wr_le32(rom, e, kDcn41GpioHpdAAbs);
        rom[e + 4u] = (uint8_t)(i * 8u);
        rom[e + 5u] = (uint8_t)(i * 8u);
        rom[e + 6u] = (uint8_t)(i + 1u);
    }

    /* DisplayObjectInfo v1.5 at 0x300 */
    typedef struct path_spec {
        uint16_t conn;
        uint16_t enc;
        uint16_t tag;
        uint8_t  i2c;
        uint8_t  hpd;
        uint32_t rate_mhz;
    } path_spec_t;

    static const path_spec_t navi48_paths[4] = {
        { 0x3113u, 0x211Eu, 0x0008u, 0x90u, 1u, 13500u }, /* DP0 (UHBR13.5) */
        { 0x3213u, 0x221Eu, 0x0080u, 0x91u, 2u, 13500u }, /* DP1 (UHBR13.5) */
        { 0x330Cu, 0x2120u, 0x0200u, 0x92u, 3u, 12000u }, /* HDMI0 (FRL 48G) */
        { 0x340Cu, 0x2220u, 0x0400u, 0x93u, 4u, 12000u }, /* HDMI1 (FRL 48G) */
    };
    static const path_spec_t navi44_paths[3] = {
        { 0x3113u, 0x211Eu, 0x0008u, 0x90u, 1u, 13500u }, /* DP0 */
        { 0x320Cu, 0x221Eu, 0x0080u, 0x91u, 2u, 12000u }, /* HDMI0 */
        { 0x330Cu, 0x2120u, 0x0200u, 0x92u, 3u, 12000u }, /* HDMI1 */
    };

    const path_spec_t *paths = sku->is_navi48 ? navi48_paths : navi44_paths;
    const size_t path_count = sku->is_navi48 ? 4u : 3u;
    const size_t disp = 0x300u;
    size_t rec_cur = 8u + path_count * 16u;

    rom[disp + 2u] = 1u;
    rom[disp + 3u] = 5u;
    wr_le16(rom, disp + 4u, 0x0001u);
    rom[disp + 6u] = (uint8_t)path_count;

    for (size_t i = 0u; i < path_count; ++i) {
        const size_t p = disp + 8u + i * 16u;
        wr_le16(rom, p + 0u, paths[i].conn);
        wr_le16(rom, p + 2u, (uint16_t)rec_cur);
        wr_le16(rom, p + 4u, paths[i].enc);
        wr_le16(rom, p + 12u, paths[i].tag);

        const size_t r = disp + rec_cur;
        rom[r + 0u] = 1u; /* I2C record */
        rom[r + 1u] = 4u;
        rom[r + 2u] = paths[i].i2c;
        rom[r + 4u] = 2u; /* HPD record */
        rom[r + 5u] = 4u;
        rom[r + 6u] = paths[i].hpd;
        rom[r + 8u] = 4u; /* Max link rate record */
        rom[r + 9u] = 8u;
        wr_le32(rom, r + 10u, paths[i].rate_mhz);
        rom[r + 16u] = 0xFFu; /* End record */
        rom[r + 17u] = 2u;
        rec_cur += 18u;
    }
    wr_le16(rom, disp, (uint16_t)rec_cur);

    /* Finalize 8-bit ROM checksum */
    rom[RDNA4_VBIOS_ROM_SIZE - 1u] = 0u;
    uint8_t sum = 0u;
    for (size_t i = 0u; i < RDNA4_VBIOS_ROM_SIZE; ++i) {
        sum = (uint8_t)(sum + rom[i]);
    }
    rom[RDNA4_VBIOS_ROM_SIZE - 1u] = (uint8_t)(0u - sum);
}

bool rdna4_pci_rom_checksum_ok(const uint8_t *rom, size_t len) {
    if (!rom || len < 512u) return false;
    uint8_t sum = 0u;
    for (size_t i = 0u; i < len; ++i) {
        sum = (uint8_t)(sum + rom[i]);
    }
    return sum == 0u;
}

static uint32_t bar_size_to_log2_mb(uint64_t bytes) {
    uint64_t mb = bytes >> 20;
    uint32_t lg = 0u;
    while ((1ULL << lg) < mb && lg < 24u) {
        lg++;
    }
    return lg;
}

static void init_pci_config_space(rdna4_pci_rom_state_t *st) {
    uint8_t *c = st->cfg;
    const rdna4_sku_profile_t *sku = st->sku;
    memset(c, 0, RDNA4_PCI_CFG_SIZE);

    wr_le16(c, 0x00u, sku->vendor_id);
    wr_le16(c, 0x02u, sku->device_id);
    wr_le16(c, 0x04u, 0x0007u); /* Command: IO | MEM | BusMaster */
    wr_le16(c, 0x06u, 0x0010u); /* Status: Capabilities List */
    c[0x08u] = sku->rev_id;
    c[0x09u] = 0x00u;           /* Prog IF */
    c[0x0Au] = 0x00u;           /* Subclass: VGA */
    c[0x0Bu] = 0x03u;           /* Class: Display */
    c[0x0Eu] = 0x80u;           /* Header type 0, multi-function (Func 0 + Func 1 HDAU) */

    /* BAR0 (64-bit prefetchable VRAM aperture) */
    st->bar0_base_gpa = 0x0000001000000000ULL;
    wr_le32(c, 0x10u, (uint32_t)(st->bar0_base_gpa & 0xFFFFFFF0u) | 0x0Cu);
    wr_le32(c, 0x14u, (uint32_t)(st->bar0_base_gpa >> 32));

    /* BAR2 (64-bit prefetchable Doorbell aperture, 8 MiB) */
    st->bar2_base_gpa = 0x0000001800000000ULL;
    wr_le32(c, 0x18u, (uint32_t)(st->bar2_base_gpa & 0xFFFFFFF0u) | 0x0Cu);
    wr_le32(c, 0x1Cu, (uint32_t)(st->bar2_base_gpa >> 32));

    /* BAR5 (32-bit non-prefetchable MMIO, 1 MiB) */
    st->bar5_base_gpa = 0x00000000FC000000ULL;
    wr_le32(c, 0x24u, (uint32_t)(st->bar5_base_gpa & 0xFFFFFFF0u));

    wr_le16(c, 0x2Cu, sku->subsys_vendor_id);
    wr_le16(c, 0x2Eu, sku->subsys_device_id);
    c[0x34u] = RDNA4_PCI_CAP_PM_OFF;

    /* PM Capability (ID 0x01) at 0x50 */
    c[RDNA4_PCI_CAP_PM_OFF + 0u] = 0x01u;
    c[RDNA4_PCI_CAP_PM_OFF + 1u] = RDNA4_PCI_CAP_MSI_OFF;
    wr_le16(c, RDNA4_PCI_CAP_PM_OFF + 2u, 0x0003u); /* PM v1.2 */
    wr_le16(c, RDNA4_PCI_CAP_PM_OFF + 4u, 0x0000u); /* PMCSR: D0 */

    /* MSI Capability (ID 0x05) at 0x68 */
    c[RDNA4_PCI_CAP_MSI_OFF + 0u] = 0x05u;
    c[RDNA4_PCI_CAP_MSI_OFF + 1u] = RDNA4_PCI_CAP_PCIE_OFF;
    wr_le16(c, RDNA4_PCI_CAP_MSI_OFF + 2u, 0x0080u); /* 64-bit capable */

    /* PCIe Express Capability (ID 0x10) at 0x80 */
    c[RDNA4_PCI_CAP_PCIE_OFF + 0u] = 0x10u;
    c[RDNA4_PCI_CAP_PCIE_OFF + 1u] = 0x00u;
    wr_le16(c, RDNA4_PCI_CAP_PCIE_OFF + 2u, 0x0002u); /* PCIe Endpoint v2 */
    /* Link Capabilities: Gen4 x16 */
    wr_le32(c, RDNA4_PCI_CAP_PCIE_OFF + 0x0Cu, 0x00000104u);
    wr_le16(c, RDNA4_PCI_CAP_PCIE_OFF + 0x12u, 0x0104u);

    /* PCIe Extended Capability: Resizable BAR (ID 0x0015, Ver 1) at 0x200 */
    wr_le32(c, RDNA4_PCI_ECAP_REBAR_OFF + 0u, 0x00010015u);
    /* Supported BAR0 sizes bitmask [31:4]: bit (4+N) = 2^N MiB.
     * Advertise 256 MiB (N=8) through 16 GiB (N=14) or 32 GiB (N=15). */
    uint32_t rebar_cap = (1u << (4u + 8u)) | (1u << (4u + 9u)) |
                         (1u << (4u + 10u)) | (1u << (4u + 11u)) |
                         (1u << (4u + 12u)) | (1u << (4u + 13u)) |
                         (1u << (4u + 14u));
    if (sku->vram_total_bytes >= (32ULL << 30)) {
        rebar_cap |= (1u << (4u + 15u));
    }
    wr_le32(c, RDNA4_PCI_ECAP_REBAR_OFF + 4u, rebar_cap);

    const uint32_t cur_log2 = bar_size_to_log2_mb(st->bar0_active_size);
    /* REBAR Control: BAR Index 0 [2:0], Num Bars 1 [7:5], BAR Size [13:8] */
    const uint32_t rebar_ctrl = (1u << 5) | ((cur_log2 & 0x3Fu) << 8);
    wr_le32(c, RDNA4_PCI_ECAP_REBAR_OFF + 8u, rebar_ctrl);
}

static void free_vram_pages(rdna4_pci_rom_state_t *st) {
    for (uint32_t i = 0u; i < RDNA4_VRAM_MAX_SPARSES; ++i) {
        if (st->vram_slots[i].used && st->vram_slots[i].data) {
            free(st->vram_slots[i].data);
        }
        st->vram_slots[i].used = false;
        st->vram_slots[i].page_index = 0u;
        st->vram_slots[i].data = NULL;
    }
    st->vram_page_count = 0u;
}

bool rdna4_pci_rom_init(rdna4_pci_rom_state_t *st, rdna4_sku_id_t sku_id) {
    if (!st) return false;
    const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(sku_id);
    if (!sku) return false;

    memset(st, 0, sizeof(*st));
    st->sku = sku;
    st->vram_total_bytes = sku->vram_total_bytes;
    st->vram_mc_base = RDNA4_VRAM_MC_BASE;
    st->bar0_active_size = sku->bar0_visible_bytes;
    st->pm_state = 0u; /* D0 */

    init_pci_config_space(st);
    build_synthetic_vbios_rom(st);
    return true;
}

void rdna4_pci_rom_destroy(rdna4_pci_rom_state_t *st) {
    if (!st) return;
    free_vram_pages(st);
}

void rdna4_pci_rom_reset(rdna4_pci_rom_state_t *st, bool evict_vram, uint32_t poison_pattern) {
    if (!st || !st->sku) return;
    st->mm_index = 0u;
    st->mm_index_hi = 0u;
    st->driver_scratch[0] = 0u;
    st->driver_scratch[1] = 0u;
    st->driver_scratch[2] = 0u;
    st->pm_state = 0u;
    init_pci_config_space(st);
    if (evict_vram) {
        free_vram_pages(st);
        st->vram_poison_pattern = poison_pattern;
        st->vram_poisoned = (poison_pattern != 0u);
    }
}

uint32_t rdna4_pci_cfg_read(const rdna4_pci_rom_state_t *st, uint32_t offset, uint32_t size) {
    if (!st || size == 0u || size > 4u || offset + size > RDNA4_PCI_CFG_SIZE) {
        return 0xFFFFFFFFu;
    }
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < size; ++i) {
        v |= ((uint32_t)st->cfg[offset + i]) << (i * 8u);
    }
    return v;
}

void rdna4_pci_cfg_write(rdna4_pci_rom_state_t *st, uint32_t offset, uint32_t size, uint32_t val) {
    if (!st || size == 0u || size > 4u || offset + size > RDNA4_PCI_CFG_SIZE) {
        return;
    }
    /* Read-only Vendor/Device ID */
    if (offset < 0x04u) return;

    /* PMCSR write updates D0 / D3hot state */
    if (offset == RDNA4_PCI_CAP_PM_OFF + 4u) {
        const uint8_t ps = (uint8_t)(val & 0x3u);
        st->pm_state = ps;
        wr_le16(st->cfg, RDNA4_PCI_CAP_PM_OFF + 4u, (uint16_t)(val & 0x8103u));
        return;
    }

    /* ReBAR Control register write updates active BAR0 window */
    if (offset == RDNA4_PCI_ECAP_REBAR_OFF + 8u && size == 4u) {
        const uint32_t req_log2 = (val >> 8) & 0x3Fu;
        (void)rdna4_pci_set_bar0_size_log2_mb(st, req_log2);
        return;
    }

    for (uint32_t i = 0u; i < size; ++i) {
        st->cfg[offset + i] = (uint8_t)((val >> (i * 8u)) & 0xFFu);
    }
}

bool rdna4_pci_set_bar0_size_log2_mb(rdna4_pci_rom_state_t *st, uint32_t size_log2_mb) {
    if (!st || !st->sku) return false;
    const uint32_t cap = rd_le32(st->cfg, RDNA4_PCI_ECAP_REBAR_OFF + 4u);
    if (size_log2_mb > 27u) return false;
    if ((cap & (1u << (4u + size_log2_mb))) == 0u) {
        return false;
    }
    const uint64_t new_size = (1ULL << size_log2_mb) << 20;
    if (new_size > st->vram_total_bytes) {
        return false;
    }
    st->bar0_active_size = new_size;
    const uint32_t ctrl = (1u << 5) | ((size_log2_mb & 0x3Fu) << 8);
    wr_le32(st->cfg, RDNA4_PCI_ECAP_REBAR_OFF + 8u, ctrl);
    return true;
}

/* ---- Sparse VRAM Backing Store ---- */
static uint32_t vram_hash_slot(uint64_t page_index) {
    uint64_t h = page_index * 11400714819323198485ULL;
    return (uint32_t)(h >> 52) & (RDNA4_VRAM_MAX_SPARSES - 1u);
}

static rdna4_vram_slot_t *vram_find_page(const rdna4_pci_rom_state_t *st, uint64_t page_index) {
    uint32_t idx = vram_hash_slot(page_index);
    for (uint32_t probe = 0u; probe < RDNA4_VRAM_MAX_SPARSES; ++probe) {
        const rdna4_vram_slot_t *s = &st->vram_slots[idx];
        if (!s->used) return NULL;
        if (s->page_index == page_index) return (rdna4_vram_slot_t *)s;
        idx = (idx + 1u) & (RDNA4_VRAM_MAX_SPARSES - 1u);
    }
    return NULL;
}

static void fill_pattern_u32(uint8_t *dst, size_t len, uint32_t pattern) {
    size_t i = 0u;
    while (i + 4u <= len) {
        wr_le32(dst, i, pattern);
        i += 4u;
    }
    while (i < len) {
        dst[i] = (uint8_t)((pattern >> ((i & 3u) * 8u)) & 0xFFu);
        i++;
    }
}

static rdna4_vram_slot_t *vram_get_or_alloc_page(rdna4_pci_rom_state_t *st, uint64_t page_index) {
    uint32_t idx = vram_hash_slot(page_index);
    for (uint32_t probe = 0u; probe < RDNA4_VRAM_MAX_SPARSES; ++probe) {
        rdna4_vram_slot_t *s = &st->vram_slots[idx];
        if (s->used && s->page_index == page_index) {
            return s;
        }
        if (!s->used) {
            uint8_t *buf = (uint8_t *)calloc(1u, RDNA4_VRAM_PAGE_SIZE);
            if (!buf) return NULL;
            if (st->vram_poisoned) {
                fill_pattern_u32(buf, RDNA4_VRAM_PAGE_SIZE, st->vram_poison_pattern);
            }
            s->used = true;
            s->page_index = page_index;
            s->data = buf;
            st->vram_page_count++;
            return s;
        }
        idx = (idx + 1u) & (RDNA4_VRAM_MAX_SPARSES - 1u);
    }
    return NULL;
}

bool rdna4_vram_read(const rdna4_pci_rom_state_t *st, uint64_t vram_off, void *dst, size_t len) {
    if (!st || !dst) return false;
    if (len == 0u) return true;
    if (vram_off > st->vram_total_bytes || len > st->vram_total_bytes - vram_off) {
        return false;
    }

    uint8_t *out = (uint8_t *)dst;
    size_t done = 0u;
    while (done < len) {
        const uint64_t cur = vram_off + done;
        const uint64_t page_idx = cur >> 12;
        const size_t page_off = (size_t)(cur & (RDNA4_VRAM_PAGE_SIZE - 1u));
        size_t chunk = RDNA4_VRAM_PAGE_SIZE - page_off;
        if (chunk > len - done) chunk = len - done;

        rdna4_vram_slot_t *slot = vram_find_page(st, page_idx);
        if (slot) {
            memcpy(out + done, slot->data + page_off, chunk);
        } else if (st->vram_poisoned) {
            for (size_t j = 0u; j < chunk; ++j) {
                const uint32_t shift = (uint32_t)(((page_off + j) & 3u) * 8u);
                out[done + j] = (uint8_t)((st->vram_poison_pattern >> shift) & 0xFFu);
            }
        } else {
            memset(out + done, 0, chunk);
        }
        done += chunk;
    }
    return true;
}

bool rdna4_vram_write(rdna4_pci_rom_state_t *st, uint64_t vram_off, const void *src, size_t len) {
    if (!st || !src) return false;
    if (len == 0u) return true;
    if (vram_off > st->vram_total_bytes || len > st->vram_total_bytes - vram_off) {
        return false;
    }

    const uint8_t *in = (const uint8_t *)src;
    size_t done = 0u;
    while (done < len) {
        const uint64_t cur = vram_off + done;
        const uint64_t page_idx = cur >> 12;
        const size_t page_off = (size_t)(cur & (RDNA4_VRAM_PAGE_SIZE - 1u));
        size_t chunk = RDNA4_VRAM_PAGE_SIZE - page_off;
        if (chunk > len - done) chunk = len - done;

        rdna4_vram_slot_t *slot = vram_get_or_alloc_page(st, page_idx);
        if (!slot) return false;
        memcpy(slot->data + page_off, in + done, chunk);
        done += chunk;
    }
    return true;
}

bool rdna4_bar0_read(const rdna4_pci_rom_state_t *st, uint64_t offset, void *dst, size_t len) {
    if (!st || !dst) return false;
    if (offset > st->bar0_active_size || len > st->bar0_active_size - offset) {
        memset(dst, 0xFF, len);
        return false;
    }
    return rdna4_vram_read(st, offset, dst, len);
}

bool rdna4_bar0_write(rdna4_pci_rom_state_t *st, uint64_t offset, const void *src, size_t len) {
    if (!st || !src) return false;
    if (offset > st->bar0_active_size || len > st->bar0_active_size - offset) {
        return false;
    }
    return rdna4_vram_write(st, offset, src, len);
}

static uint64_t mm_index_vram_addr(const rdna4_pci_rom_state_t *st) {
    const uint64_t lo = (uint64_t)(st->mm_index & 0x7FFFFFFCu);
    const uint64_t hi = ((uint64_t)st->mm_index_hi) << 31;
    return hi | lo;
}

bool rdna4_pci_mmio_read(rdna4_pci_rom_state_t *st, uint32_t reg_dw, uint32_t *out_val) {
    if (!st || !out_val) return false;
    switch (reg_dw) {
        case RDNA4_REG_MM_INDEX:
            *out_val = st->mm_index;
            return true;
        case RDNA4_REG_MM_INDEX_HI:
            *out_val = st->mm_index_hi;
            return true;
        case RDNA4_REG_MM_DATA:
            if ((st->mm_index & 0x80000000u) != 0u) {
                uint32_t v = 0xFFFFFFFFu;
                (void)rdna4_vram_read(st, mm_index_vram_addr(st), &v, sizeof(v));
                *out_val = v;
            } else {
                *out_val = 0u;
            }
            return true;
        case RDNA4_REG_RCC_CONFIG_MEMSIZE:
            *out_val = (uint32_t)(st->vram_total_bytes >> 20);
            return true;
        case RDNA4_REG_DRIVER_SCRATCH_0:
            *out_val = st->driver_scratch[0];
            return true;
        case RDNA4_REG_DRIVER_SCRATCH_1:
            *out_val = st->driver_scratch[1];
            return true;
        case RDNA4_REG_DRIVER_SCRATCH_2:
            *out_val = st->driver_scratch[2];
            return true;
        default:
            return false;
    }
}

bool rdna4_pci_mmio_write(rdna4_pci_rom_state_t *st, uint32_t reg_dw, uint32_t val) {
    if (!st) return false;
    switch (reg_dw) {
        case RDNA4_REG_MM_INDEX:
            st->mm_index = val;
            return true;
        case RDNA4_REG_MM_INDEX_HI:
            st->mm_index_hi = val;
            return true;
        case RDNA4_REG_MM_DATA:
            if ((st->mm_index & 0x80000000u) != 0u) {
                (void)rdna4_vram_write(st, mm_index_vram_addr(st), &val, sizeof(val));
            }
            return true;
        case RDNA4_REG_DRIVER_SCRATCH_0:
            st->driver_scratch[0] = val;
            return true;
        case RDNA4_REG_DRIVER_SCRATCH_1:
            st->driver_scratch[1] = val;
            return true;
        case RDNA4_REG_DRIVER_SCRATCH_2:
            st->driver_scratch[2] = val;
            return true;
        default:
            return false;
    }
}

const uint8_t *rdna4_pci_get_rom(const rdna4_pci_rom_state_t *st, size_t *out_size) {
    if (!st) return NULL;
    if (out_size) *out_size = st->rom_size;
    return st->rom;
}
