/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet_rdna4_qemu.c: Standard QEMU PCIe device plugin shell exposing:
 *   - Function 0: `-device garnet-rdna4,sku=navi44-fullbar|navi44-smallbar|navi48-fullbar|navi48-smallbar|navi48-pro-fullbar|navi48-pro-smallbar`
 *                 (also accepts split `sku=navi44|navi48|navi48-pro,bar=full|small`)
 *   - Function 1: `-device garnet-hdau` (1002:ab40) with independent AddressSpace/IOMMU
 *
 * Delegates register, VRAM, GPUVM, MES, DCN 4.01, VCN 5.0, and HDAU behavior
 * to the hardware model under tools/emu/rdna4/, while bridging PCI config space,
 * BAR0/BAR2/BAR5/ROM apertures, intel-iommu DMA & DMAR fault injection, PCI
 * PMCSR S3 D3cold->D0 resets, and live QOM/QMP triggers.
 */

#ifdef GARNET_QEMU_CI_MOCK
#include "garnet_qemu_mock_api.h"
#include "qemu_ci_mock.h"
#else
#include "qemu/osdep.h"
#include "exec/memory.h"
#include "hw/pci/msi.h"
#include "hw/pci/pci_device.h"
#include "hw/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qom/object.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdna4_emu_device.h"

#define TYPE_GARNET_RDNA4 "garnet-rdna4"
#define TYPE_GARNET_HDAU  "garnet-hdau"

#define GARNET_DMAR_DOMAIN_ANY 0xFFFFFFFFu
#define GARNET_DMAR_DIR_READ   0x1u
#define GARNET_DMAR_DIR_WRITE  0x2u
#define GARNET_DMAR_DIR_RW     (GARNET_DMAR_DIR_READ | GARNET_DMAR_DIR_WRITE)

#ifndef GARNET_QEMU_CI_MOCK
typedef enum GarnetDmarFaultKind {
    GARNET_DMAR_FAULT_NONE = 0,
    GARNET_DMAR_FAULT_UNMAPPED,
    GARNET_DMAR_FAULT_UAF,
    GARNET_DMAR_FAULT_PERM,
    GARNET_DMAR_FAULT_CROSS_DOMAIN,
    GARNET_DMAR_FAULT_BUS_MASTER_OFF,
    GARNET_DMAR_FAULT_POWER_STATE_D3,
    GARNET_DMAR_FAULT_NO_PEER,
    GARNET_DMAR_FAULT_INJECTED,
} GarnetDmarFaultKind;

typedef struct GarnetDmarDiag {
    uint64_t            dma_reads;
    uint64_t            dma_writes;
    uint64_t            fault_count;
    uint64_t            injected_hits;
    GarnetDmarFaultKind last_reason;
    uint32_t            last_domain;
    uint32_t            last_owner_domain;
    uint64_t            last_iova;
    uint64_t            last_len;
    bool                last_is_write;
} GarnetDmarDiag;
#endif

typedef struct GarnetDmarInjectRule {
    bool              active;
    bool              continuous;
    uint32_t          domain_match; /* 0, 1, or GARNET_DMAR_DOMAIN_ANY */
    uint64_t          iova_base;
    uint64_t          iova_size;    /* 0 matches any address */
    uint32_t          dir_mask;     /* GARNET_DMAR_DIR_* */
    uint32_t          remaining;    /* countdown when !continuous */
    rdna4_trap_code_t trap_code;
} GarnetDmarInjectRule;

OBJECT_DECLARE_SIMPLE_TYPE(GarnetRdna4State, GARNET_RDNA4)
OBJECT_DECLARE_SIMPLE_TYPE(GarnetHdauState, GARNET_HDAU)

struct GarnetRdna4State {
    PCIDevice            parent_obj;
    bool                 props_initialized;
    char                *prop_sku;
    char                *prop_bar;
    bool                 prop_dmar_strict;
    bool                 prop_s3_vram_loss;
    uint32_t             prop_s3_vram_poison;
    bool                 prop_attach_default_sinks;
    MemoryRegion         bar0_vram;
    MemoryRegion         bar2_doorbell;
    MemoryRegion         bar5_mmio;
    MemoryRegion         rom_bar;
    rdna4_emu_device_t   emu;
    PCIDevice           *hdau_peer; /* Companion Function 1 PCIDevice */
    GarnetDmarDiag       dmar_diag;
    GarnetDmarInjectRule dmar_inject;
#ifdef GARNET_QEMU_CI_MOCK
    char                *mock_sku_owned;
    char                *mock_bar_owned;
#endif
};

struct GarnetHdauState {
    PCIDevice           parent_obj;
    MemoryRegion        bar0_hda;
    GarnetRdna4State   *gpu_peer;
    rdna4_emu_device_t *emu;
};

/* ---- Helpers ---- */
static const char *dmar_fault_kind_name(GarnetDmarFaultKind kind) {
    switch (kind) {
        case GARNET_DMAR_FAULT_NONE:           return "none";
        case GARNET_DMAR_FAULT_UNMAPPED:       return "unmapped";
        case GARNET_DMAR_FAULT_UAF:            return "uaf";
        case GARNET_DMAR_FAULT_PERM:           return "perm";
        case GARNET_DMAR_FAULT_CROSS_DOMAIN:   return "cross-domain";
        case GARNET_DMAR_FAULT_BUS_MASTER_OFF: return "bus-master-off";
        case GARNET_DMAR_FAULT_POWER_STATE_D3: return "power-state-d3";
        case GARNET_DMAR_FAULT_NO_PEER:        return "no-peer";
        case GARNET_DMAR_FAULT_INJECTED:       return "injected";
        default:                               return "unknown";
    }
}

static uint32_t all_ones_for_len(int len) {
    switch (len) {
        case 1:  return 0xFFu;
        case 2:  return 0xFFFFu;
        default: return 0xFFFFFFFFu;
    }
}

static void apply_default_props_if_unset(GarnetRdna4State *s) {
    if (!s->props_initialized) {
        s->prop_dmar_strict = true;
        s->prop_s3_vram_loss = true;
        s->prop_s3_vram_poison = 0xDEADBEEFu;
        s->prop_attach_default_sinks = true;
        s->props_initialized = true;
    }
}

/* ---- SKU / BAR Property Resolution (Fail-Closed) ---- */
static bool resolve_sku_profile(const char *sku_str, const char *bar_str,
                                rdna4_sku_id_t *out_sku, Error **errp) {
    int bar_override = -1; /* -1=unset, 0=full, 1=small */
    if (bar_str != NULL && bar_str[0] != '\0') {
        if (strcmp(bar_str, "full") == 0) {
            bar_override = 0;
        } else if (strcmp(bar_str, "small") == 0) {
            bar_override = 1;
        } else {
            error_setg(errp, "garnet-rdna4: invalid bar='%s' (expected 'full' or 'small')", bar_str);
            return false;
        }
    }

    if (sku_str == NULL || sku_str[0] == '\0') {
        *out_sku = (bar_override == 1)
                       ? RDNA4_SKU_NAVI48_16G_SMALL_BAR
                       : RDNA4_SKU_NAVI48_16G_FULL_BAR;
        return true;
    }

    typedef struct SkuAlias {
        const char    *name;
        rdna4_sku_id_t id;
        bool           is_small;
    } SkuAlias;

    static const SkuAlias kCombinedAliases[] = {
        { "navi44-fullbar",      RDNA4_SKU_NAVI44_FULL_BAR,      false },
        { "navi44-16g-fullbar",  RDNA4_SKU_NAVI44_FULL_BAR,      false },
        { "navi44-smallbar",     RDNA4_SKU_NAVI44_SMALL_BAR,     true  },
        { "navi44-16g-smallbar", RDNA4_SKU_NAVI44_SMALL_BAR,     true  },
        { "navi48-fullbar",      RDNA4_SKU_NAVI48_16G_FULL_BAR,  false },
        { "navi48-16g-fullbar",  RDNA4_SKU_NAVI48_16G_FULL_BAR,  false },
        { "navi48-smallbar",     RDNA4_SKU_NAVI48_16G_SMALL_BAR, true  },
        { "navi48-16g-smallbar", RDNA4_SKU_NAVI48_16G_SMALL_BAR, true  },
        { "navi48-pro-fullbar",  RDNA4_SKU_NAVI48_32G_FULL_BAR,  false },
        { "navi48-32g-fullbar",  RDNA4_SKU_NAVI48_32G_FULL_BAR,  false },
        { "navi48-pro-smallbar", RDNA4_SKU_NAVI48_32G_SMALL_BAR, true  },
        { "navi48-32g-smallbar", RDNA4_SKU_NAVI48_32G_SMALL_BAR, true  },
    };

    for (size_t i = 0u; i < sizeof(kCombinedAliases) / sizeof(kCombinedAliases[0]); ++i) {
        if (strcmp(sku_str, kCombinedAliases[i].name) == 0) {
            if (bar_override != -1 && (bar_override == 1) != kCombinedAliases[i].is_small) {
                error_setg(errp, "garnet-rdna4: conflicting sku='%s' and bar='%s'", sku_str, bar_str);
                return false;
            }
            *out_sku = kCombinedAliases[i].id;
            return true;
        }
    }

    const bool small = (bar_override == 1);
    if (strcmp(sku_str, "navi44") == 0) {
        *out_sku = small ? RDNA4_SKU_NAVI44_SMALL_BAR : RDNA4_SKU_NAVI44_FULL_BAR;
        return true;
    }
    if (strcmp(sku_str, "navi48") == 0) {
        *out_sku = small ? RDNA4_SKU_NAVI48_16G_SMALL_BAR : RDNA4_SKU_NAVI48_16G_FULL_BAR;
        return true;
    }
    if (strcmp(sku_str, "navi48-pro") == 0) {
        *out_sku = small ? RDNA4_SKU_NAVI48_32G_SMALL_BAR : RDNA4_SKU_NAVI48_32G_FULL_BAR;
        return true;
    }

    error_setg(errp,
               "garnet-rdna4: unsupported sku='%s' (expected navi44-fullbar, navi44-smallbar, "
               "navi48-fullbar, navi48-smallbar, navi48-pro-fullbar, or navi48-pro-smallbar)",
               sku_str);
    return false;
}

/* ---- QEMU AddressSpace / intel-iommu DMA & DMAR Fault-Injection Bridge ----
 * Domain 0 (GPU Func 0) routes through GarnetRdna4State's PCIDevice AddressSpace.
 * Domain 1 (GarnetHDAU Func 1) routes through GarnetHdauState's own PCIDevice
 * AddressSpace so VT-d / intel-iommu enforces strict per-function isolation.
 */
static PCIDevice *select_dma_pci_dev(GarnetRdna4State *s, uint32_t domain_id) {
    if (domain_id == RDNA4_IOMMU_DOMAIN_HDAU) {
        return s->hdau_peer;
    }
    if (domain_id == RDNA4_IOMMU_DOMAIN_GPU) {
        return &s->parent_obj;
    }
    return NULL;
}

static void record_dmar_fault(GarnetRdna4State *s,
                              GarnetDmarFaultKind reason,
                              uint32_t domain_id,
                              uint32_t owner_domain,
                              uint64_t iova,
                              size_t len,
                              bool is_write,
                              bool push_trap,
                              rdna4_trap_code_t trap_code,
                              const char *origin,
                              const char *detail_text) {
    s->dmar_diag.fault_count++;
    s->dmar_diag.last_reason = reason;
    s->dmar_diag.last_domain = domain_id;
    s->dmar_diag.last_owner_domain = owner_domain;
    s->dmar_diag.last_iova = iova;
    s->dmar_diag.last_len = (uint64_t)len;
    s->dmar_diag.last_is_write = is_write;

    if (push_trap) {
        char msg[128];
        snprintf(msg, sizeof(msg), "DMAR %s %s at IOVA 0x%llx (len=%zu, dom=%u): %s",
                 is_write ? "write" : "read",
                 dmar_fault_kind_name(reason),
                 (unsigned long long)iova,
                 len,
                 domain_id,
                 detail_text ? detail_text : "rejected");
        rdna4_trap_record_push(&s->emu.traps,
                               trap_code,
                               true,
                               domain_id,
                               iova,
                               (reason == GARNET_DMAR_FAULT_CROSS_DOMAIN) ? owner_domain : (uint32_t)len,
                               origin ? origin : "qemu/dmar",
                               msg);
    }
}

static bool dmar_inject_matches(GarnetRdna4State *s, uint32_t domain_id,
                                uint64_t iova, size_t len, bool is_write) {
    GarnetDmarInjectRule *r = &s->dmar_inject;
    if (!r->active) return false;
    if (r->domain_match != GARNET_DMAR_DOMAIN_ANY && r->domain_match != domain_id) {
        return false;
    }
    const uint32_t req_dir = is_write ? GARNET_DMAR_DIR_WRITE : GARNET_DMAR_DIR_READ;
    if ((r->dir_mask & req_dir) == 0u) {
        return false;
    }
    if (r->iova_size != 0u) {
        const uint64_t end_req = (iova <= UINT64_MAX - (uint64_t)len) ? (iova + (uint64_t)len) : UINT64_MAX;
        const uint64_t end_rule = (r->iova_base <= UINT64_MAX - r->iova_size)
                                      ? (r->iova_base + r->iova_size)
                                      : UINT64_MAX;
        if (iova >= end_rule || end_req <= r->iova_base) {
            return false;
        }
    }
    s->dmar_diag.injected_hits++;
    if (!r->continuous && r->remaining > 0u) {
        r->remaining--;
        if (r->remaining == 0u) {
            r->active = false;
        }
    }
    return true;
}

static bool qemu_dma_transfer(GarnetRdna4State *s, uint32_t domain_id,
                              uint64_t iova, void *buf, size_t len, bool is_write) {
    if (!s || !buf || len == 0u) return false;

    PCIDevice *pdev = select_dma_pci_dev(s, domain_id);
    if (!pdev) {
        if (!is_write) memset(buf, 0xFF, len);
        record_dmar_fault(s, GARNET_DMAR_FAULT_NO_PEER, domain_id, domain_id,
                          iova, len, is_write, false, RDNA4_TRAP_IOMMU_UNMAPPED,
                          "qemu/dmar", "missing PCIe function peer");
        return false;
    }

    const uint8_t fn_pm = (domain_id == RDNA4_IOMMU_DOMAIN_HDAU)
                              ? s->emu.vcn_hdau.hdau.pm_state
                              : s->emu.pci.pm_state;
    if (s->emu.in_d3cold || fn_pm >= 3u) {
        if (!is_write) memset(buf, 0xFF, len);
        record_dmar_fault(s, GARNET_DMAR_FAULT_POWER_STATE_D3, domain_id, domain_id,
                          iova, len, is_write, true, RDNA4_TRAP_IOMMU_PERM,
                          "qemu/dmar", "DMA attempted while PCI function is in D3");
        return false;
    }

    const uint16_t pci_cmd = pci_get_word(pdev->config + PCI_COMMAND);
    if (s->prop_dmar_strict && (pci_cmd & PCI_COMMAND_MASTER) == 0u) {
        if (!is_write) memset(buf, 0xFF, len);
        record_dmar_fault(s, GARNET_DMAR_FAULT_BUS_MASTER_OFF, domain_id, domain_id,
                          iova, len, is_write, true, RDNA4_TRAP_IOMMU_PERM,
                          "qemu/dmar", "PCI_COMMAND_MASTER disabled");
        return false;
    }

    if (dmar_inject_matches(s, domain_id, iova, len, is_write)) {
        if (!is_write) memset(buf, 0xFF, len);
        record_dmar_fault(s, GARNET_DMAR_FAULT_INJECTED, domain_id, domain_id,
                          iova, len, is_write, true, s->dmar_inject.trap_code,
                          "qemu/dmar-inject", "injected DMAR fault");
        return false;
    }

    const MemTxResult tx = pci_dma_rw(pdev, iova, buf, (uint64_t)len,
                                      is_write ? DMA_DIRECTION_FROM_DEVICE : DMA_DIRECTION_TO_DEVICE,
                                      MEMTXATTRS_UNSPECIFIED);
    if (tx == MEMTX_OK) {
        if (is_write) {
            s->dmar_diag.dma_writes++;
        } else {
            s->dmar_diag.dma_reads++;
        }
        return true;
    }

    if (!is_write) memset(buf, 0xFF, len);

    GarnetDmarFaultKind kind = GARNET_DMAR_FAULT_UNMAPPED;
    rdna4_trap_code_t trap = RDNA4_TRAP_IOMMU_UNMAPPED;
    uint32_t owner_dom = domain_id;
    bool push_specific = false;
    const char *detail = "unmapped IOVA in PCIe AddressSpace";

#ifdef GARNET_QEMU_CI_MOCK
    switch (pdev->last_dma_fault_reason) {
        case QEMU_MOCK_IOMMU_FAULT_UAF:
            kind = GARNET_DMAR_FAULT_UAF;
            trap = RDNA4_TRAP_IOMMU_UAF;
            push_specific = true;
            detail = "post-unmap DMA use-after-free";
            break;
        case QEMU_MOCK_IOMMU_FAULT_CROSS_DOMAIN:
            kind = GARNET_DMAR_FAULT_CROSS_DOMAIN;
            trap = RDNA4_TRAP_IOMMU_CROSS_DOMAIN;
            owner_dom = pdev->last_dma_fault_owner_domain;
            push_specific = true;
            detail = "cross-domain IOVA violation";
            break;
        case QEMU_MOCK_IOMMU_FAULT_PERM:
            kind = GARNET_DMAR_FAULT_PERM;
            trap = RDNA4_TRAP_IOMMU_PERM;
            push_specific = true;
            detail = "IOMMU read/write permission denied";
            break;
        case QEMU_MOCK_IOMMU_FAULT_UNMAPPED:
        default:
            break;
    }
#else
    if (tx == MEMTX_ACCESS_ERROR) {
        kind = GARNET_DMAR_FAULT_PERM;
        trap = RDNA4_TRAP_IOMMU_PERM;
        push_specific = true;
        detail = "intel-iommu AddressSpace access error";
    }
#endif

    record_dmar_fault(s, kind, domain_id, owner_dom, iova, len, is_write,
                      push_specific, trap, "qemu/dmar", detail);
    return false;
}

static bool qemu_dma_read_cb(void *ctx, uint32_t domain_id, uint64_t iova, void *dst, size_t len) {
    return qemu_dma_transfer((GarnetRdna4State *)ctx, domain_id, iova, dst, len, false);
}

static bool qemu_dma_write_cb(void *ctx, uint32_t domain_id, uint64_t iova, const void *src, size_t len) {
    return qemu_dma_transfer((GarnetRdna4State *)ctx, domain_id, iova, (void *)src, len, true);
}

static void qemu_raise_irq_cb(void *ctx, uint32_t func, uint32_t vector, uint32_t src_id) {
    (void)src_id;
    GarnetRdna4State *s = (GarnetRdna4State *)ctx;
    PCIDevice *pdev = (func == 1u && s->hdau_peer) ? s->hdau_peer : &s->parent_obj;
    msi_notify(pdev, vector);
}

/* ---- Function 0 BAR0 (VRAM), BAR2 (Doorbell), BAR5 (MMIO), Expansion ROM ---- */
static uint64_t garnet_bar0_read(void *opaque, uint64_t addr, unsigned size) {
    GarnetRdna4State *s = (GarnetRdna4State *)opaque;
    uint64_t val = 0u;
    if (size > sizeof(val)) size = sizeof(val);
    if (!rdna4_emu_bar0_read(&s->emu, addr, &val, size)) {
        if (size == 8u) return UINT64_MAX;
        return (1ULL << (size * 8u)) - 1ULL;
    }
    return val;
}

static void garnet_bar0_write(void *opaque, uint64_t addr, uint64_t data, unsigned size) {
    GarnetRdna4State *s = (GarnetRdna4State *)opaque;
    if (size > sizeof(data)) size = sizeof(data);
    (void)rdna4_emu_bar0_write(&s->emu, addr, &data, size);
}

static const MemoryRegionOps garnet_bar0_ops = {
    .read = garnet_bar0_read,
    .write = garnet_bar0_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static uint64_t garnet_bar2_read(void *opaque, uint64_t addr, unsigned size) {
    GarnetRdna4State *s = (GarnetRdna4State *)opaque;
    (void)addr;
    if (s->emu.in_d3cold || s->emu.psp_smu.smu.baco_entered) {
        return (size >= 8u) ? UINT64_MAX : ((1ULL << (size * 8u)) - 1ULL);
    }
    return 0u;
}

static void garnet_bar2_write(void *opaque, uint64_t addr, uint64_t data, unsigned size) {
    (void)size;
    GarnetRdna4State *s = (GarnetRdna4State *)opaque;
    (void)rdna4_emu_bar2_write(&s->emu, addr, data);
}

static const MemoryRegionOps garnet_bar2_ops = {
    .read = garnet_bar2_read,
    .write = garnet_bar2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static uint64_t garnet_bar5_read(void *opaque, uint64_t addr, unsigned size) {
    GarnetRdna4State *s = (GarnetRdna4State *)opaque;
    return rdna4_emu_bar5_read(&s->emu, addr, size);
}

static void garnet_bar5_write(void *opaque, uint64_t addr, uint64_t data, unsigned size) {
    GarnetRdna4State *s = (GarnetRdna4State *)opaque;
    rdna4_emu_bar5_write(&s->emu, addr, data, size);
}

static const MemoryRegionOps garnet_bar5_ops = {
    .read = garnet_bar5_read,
    .write = garnet_bar5_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t garnet_rom_read(void *opaque, uint64_t addr, unsigned size) {
    GarnetRdna4State *s = (GarnetRdna4State *)opaque;
    if (size == 0u || size > 4u || s->emu.in_d3cold) {
        return all_ones_for_len((int)size);
    }
    size_t rom_len = 0u;
    const uint8_t *rom = rdna4_pci_get_rom(&s->emu.pci, &rom_len);
    if (!rom || addr >= rom_len || size > rom_len - addr) {
        return all_ones_for_len((int)size);
    }
    uint64_t v = 0u;
    for (unsigned i = 0u; i < size; ++i) {
        v |= ((uint64_t)rom[addr + i]) << (i * 8u);
    }
    return v;
}

static void garnet_rom_write(void *opaque, uint64_t addr, uint64_t data, unsigned size) {
    (void)opaque; (void)addr; (void)data; (void)size;
}

static const MemoryRegionOps garnet_rom_ops = {
    .read = garnet_rom_read,
    .write = garnet_rom_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- Function 0 PCIe Configuration Space (BAR sizing, ReBAR, PMCSR S3) ---- */
static bool is_emu_owned_cfg_range(uint32_t addr) {
    if (addr >= RDNA4_PCI_CAP_PM_OFF && addr < RDNA4_PCI_CAP_PM_OFF + 8u) {
        return true;
    }
    if (addr >= RDNA4_PCI_CAP_PCIE_OFF && addr < RDNA4_PCI_CAP_PCIE_OFF + 0x40u) {
        return true;
    }
    return addr >= 0x100u;
}

static uint32_t garnet_pci_cfg_read(PCIDevice *d, uint32_t addr, int len) {
    GarnetRdna4State *s = GARNET_RDNA4(d);
    if (s->emu.in_d3cold) {
        return all_ones_for_len(len);
    }
    if (is_emu_owned_cfg_range(addr)) {
        return rdna4_emu_pci_cfg_read(&s->emu, 0u, addr, (uint32_t)len);
    }
    return pci_default_read_config(d, addr, len);
}

static void garnet_sync_bar0_region_size(GarnetRdna4State *s) {
    if (s->bar0_vram.size != s->emu.pci.bar0_active_size) {
        memory_region_set_size(&s->bar0_vram, s->emu.pci.bar0_active_size);
    }
}

static void garnet_pci_cfg_write(PCIDevice *d, uint32_t addr, uint32_t val, int len) {
    GarnetRdna4State *s = GARNET_RDNA4(d);
    if (s->emu.in_d3cold) {
        return;
    }
    const uint8_t prev_pm = s->emu.pci.pm_state;

    pci_default_write_config(d, addr, val, len);
    rdna4_emu_pci_cfg_write(&s->emu, 0u, addr, (uint32_t)len, val);

    /* PCI PM 1.2 No_Soft_Reset=0: D3hot -> D0 triggers cold internal reset */
    if (addr == RDNA4_PCI_CAP_PM_OFF + 4u && prev_pm == 3u && s->emu.pci.pm_state == 0u) {
        if (s->prop_s3_vram_loss) {
            rdna4_emu_s3_enter_d3cold(&s->emu, true, s->prop_s3_vram_poison);
            rdna4_emu_s3_resume_d0(&s->emu);
        } else {
            rdna4_emu_reset(&s->emu);
            s->emu.s3_cycle_count++;
        }
        garnet_sync_bar0_region_size(s);
    }

    /* PCIe ReBAR control write resizes BAR0 MemoryRegion dynamically */
    if (addr == RDNA4_PCI_ECAP_REBAR_OFF + 8u) {
        garnet_sync_bar0_region_size(s);
    }
}

/* ---- Live QOM / QMP Control Hooks (hpd-event, s3-state, dmar-fault, dmar-status) ---- */
static bool parse_u64_strict(const char *str, uint64_t *out_val) {
    if (!str || str[0] == '\0') return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(str, &end, 0);
    if (errno != 0 || end == str || *end != '\0') return false;
    *out_val = (uint64_t)v;
    return true;
}

static char *garnet_prop_get_hpd_event(Object *obj, Error **errp) {
    (void)errp;
    GarnetRdna4State *s = GARNET_RDNA4(obj);
    return g_strdup_printf("p0=%u,p1=%u,p2=%u,p3=%u",
                           s->emu.dcn.ports[0].connected ? 1u : 0u,
                           s->emu.dcn.ports[1].connected ? 1u : 0u,
                           s->emu.dcn.ports[2].connected ? 1u : 0u,
                           s->emu.dcn.ports[3].connected ? 1u : 0u);
}

static void garnet_prop_set_hpd_event(Object *obj, const char *value, Error **errp) {
    GarnetRdna4State *s = GARNET_RDNA4(obj);
    if (!value || value[0] == '\0') {
        error_setg(errp, "garnet-rdna4: hpd-event requires 'port=<0..3>,connected=<0|1>[,short=<0|1>]'");
        return;
    }

    char buf[128];
    if (strlen(value) >= sizeof(buf)) {
        error_setg(errp, "garnet-rdna4: hpd-event string too long");
        return;
    }
    memcpy(buf, value, strlen(value) + 1u);

    bool has_port = false;
    bool has_conn = false;
    uint32_t port = 0u;
    bool connected = false;
    bool short_irq = false;

    char *cur = buf;
    while (cur && *cur != '\0') {
        char *comma = strchr(cur, ',');
        if (comma) *comma = '\0';
        char *eq = strchr(cur, '=');
        if (!eq) {
            error_setg(errp, "garnet-rdna4: malformed hpd-event token '%s'", cur);
            return;
        }
        *eq = '\0';
        const char *k = cur;
        const char *v = eq + 1;
        uint64_t num = 0u;
        if (!parse_u64_strict(v, &num)) {
            error_setg(errp, "garnet-rdna4: invalid numeric value '%s' for hpd-event key '%s'", v, k);
            return;
        }
        if (strcmp(k, "port") == 0) {
            if (num >= RDNA4_DCN_MAX_PORTS) {
                error_setg(errp, "garnet-rdna4: hpd-event port %llu out of range (0..%u)",
                           (unsigned long long)num, RDNA4_DCN_MAX_PORTS - 1u);
                return;
            }
            port = (uint32_t)num;
            has_port = true;
        } else if (strcmp(k, "connected") == 0) {
            if (num > 1u) {
                error_setg(errp, "garnet-rdna4: hpd-event connected must be 0 or 1");
                return;
            }
            connected = (num != 0u);
            has_conn = true;
        } else if (strcmp(k, "short") == 0) {
            if (num > 1u) {
                error_setg(errp, "garnet-rdna4: hpd-event short must be 0 or 1");
                return;
            }
            short_irq = (num != 0u);
        } else {
            error_setg(errp, "garnet-rdna4: unknown hpd-event key '%s'", k);
            return;
        }
        cur = comma ? (comma + 1) : NULL;
    }

    if (!has_port || !has_conn) {
        error_setg(errp, "garnet-rdna4: hpd-event requires both port and connected keys");
        return;
    }
    rdna4_dcn4_hotplug(&s->emu.dcn, port, connected, short_irq);
}

static char *garnet_prop_get_s3_state(Object *obj, Error **errp) {
    (void)errp;
    GarnetRdna4State *s = GARNET_RDNA4(obj);
    const char *st = s->emu.in_d3cold ? "d3cold" : (s->emu.pci.pm_state >= 3u ? "d3hot" : "d0");
    return g_strdup_printf("state=%s,cycles=%u", st, s->emu.s3_cycle_count);
}

static void garnet_prop_set_s3_state(Object *obj, const char *value, Error **errp) {
    GarnetRdna4State *s = GARNET_RDNA4(obj);
    if (!value || value[0] == '\0') {
        error_setg(errp, "garnet-rdna4: s3-state expects 'd3cold', 'd3cold:retain', 'd3cold:0x<poison>', or 'd0'");
        return;
    }
    if (strcmp(value, "d3cold") == 0) {
        rdna4_emu_s3_enter_d3cold(&s->emu, s->prop_s3_vram_loss, s->prop_s3_vram_poison);
        return;
    }
    if (strcmp(value, "d3cold:retain") == 0) {
        rdna4_emu_s3_enter_d3cold(&s->emu, false, 0u);
        return;
    }
    if (strncmp(value, "d3cold:", 7u) == 0) {
        uint64_t poison = 0u;
        if (!parse_u64_strict(value + 7u, &poison) || poison > UINT32_MAX) {
            error_setg(errp, "garnet-rdna4: invalid s3-state poison pattern '%s'", value + 7u);
            return;
        }
        rdna4_emu_s3_enter_d3cold(&s->emu, true, (uint32_t)poison);
        return;
    }
    if (strcmp(value, "d0") == 0) {
        rdna4_emu_s3_resume_d0(&s->emu);
        garnet_sync_bar0_region_size(s);
        return;
    }
    error_setg(errp, "garnet-rdna4: unsupported s3-state '%s'", value);
}

static char *garnet_prop_get_dmar_fault(Object *obj, Error **errp) {
    (void)errp;
    GarnetRdna4State *s = GARNET_RDNA4(obj);
    const GarnetDmarInjectRule *r = &s->dmar_inject;
    const char *dir = (r->dir_mask == GARNET_DMAR_DIR_READ)
                          ? "r"
                          : ((r->dir_mask == GARNET_DMAR_DIR_WRITE) ? "w" : "rw");
    char dom_buf[16];
    if (r->domain_match == GARNET_DMAR_DOMAIN_ANY) {
        snprintf(dom_buf, sizeof(dom_buf), "any");
    } else {
        snprintf(dom_buf, sizeof(dom_buf), "%u", r->domain_match);
    }
    return g_strdup_printf("active=%u,domain=%s,iova=0x%llx,size=0x%llx,dir=%s,remaining=%u,hits=%llu",
                           r->active ? 1u : 0u,
                           dom_buf,
                           (unsigned long long)r->iova_base,
                           (unsigned long long)r->iova_size,
                           dir,
                           r->remaining,
                           (unsigned long long)s->dmar_diag.injected_hits);
}

static void garnet_prop_set_dmar_fault(Object *obj, const char *value, Error **errp) {
    GarnetRdna4State *s = GARNET_RDNA4(obj);
    if (!value || value[0] == '\0') {
        error_setg(errp, "garnet-rdna4: dmar-fault expects 'off', 'next', or key=val CSV");
        return;
    }
    if (strcmp(value, "off") == 0 || strcmp(value, "clear") == 0) {
        memset(&s->dmar_inject, 0, sizeof(s->dmar_inject));
        return;
    }
    if (strcmp(value, "next") == 0) {
        memset(&s->dmar_inject, 0, sizeof(s->dmar_inject));
        s->dmar_inject.active = true;
        s->dmar_inject.continuous = false;
        s->dmar_inject.domain_match = GARNET_DMAR_DOMAIN_ANY;
        s->dmar_inject.dir_mask = GARNET_DMAR_DIR_RW;
        s->dmar_inject.remaining = 1u;
        s->dmar_inject.trap_code = RDNA4_TRAP_IOMMU_UNMAPPED;
        return;
    }

    char buf[256];
    if (strlen(value) >= sizeof(buf)) {
        error_setg(errp, "garnet-rdna4: dmar-fault specification too long");
        return;
    }
    memcpy(buf, value, strlen(value) + 1u);

    GarnetDmarInjectRule next_rule;
    memset(&next_rule, 0, sizeof(next_rule));
    next_rule.active = true;
    next_rule.continuous = false;
    next_rule.domain_match = GARNET_DMAR_DOMAIN_ANY;
    next_rule.dir_mask = GARNET_DMAR_DIR_RW;
    next_rule.remaining = 1u;
    next_rule.trap_code = RDNA4_TRAP_IOMMU_UNMAPPED;

    char *cur = buf;
    while (cur && *cur != '\0') {
        char *comma = strchr(cur, ',');
        if (comma) *comma = '\0';
        char *eq = strchr(cur, '=');
        if (!eq) {
            error_setg(errp, "garnet-rdna4: malformed dmar-fault token '%s'", cur);
            return;
        }
        *eq = '\0';
        const char *k = cur;
        const char *v = eq + 1;

        if (strcmp(k, "domain") == 0) {
            if (strcmp(v, "any") == 0) {
                next_rule.domain_match = GARNET_DMAR_DOMAIN_ANY;
            } else {
                uint64_t dom = 0u;
                if (!parse_u64_strict(v, &dom) || dom >= RDNA4_IOMMU_MAX_DOMAINS) {
                    error_setg(errp, "garnet-rdna4: invalid dmar-fault domain '%s'", v);
                    return;
                }
                next_rule.domain_match = (uint32_t)dom;
            }
        } else if (strcmp(k, "iova") == 0) {
            if (!parse_u64_strict(v, &next_rule.iova_base)) {
                error_setg(errp, "garnet-rdna4: invalid dmar-fault iova '%s'", v);
                return;
            }
        } else if (strcmp(k, "size") == 0) {
            if (!parse_u64_strict(v, &next_rule.iova_size)) {
                error_setg(errp, "garnet-rdna4: invalid dmar-fault size '%s'", v);
                return;
            }
        } else if (strcmp(k, "dir") == 0) {
            if (strcmp(v, "r") == 0 || strcmp(v, "read") == 0) {
                next_rule.dir_mask = GARNET_DMAR_DIR_READ;
            } else if (strcmp(v, "w") == 0 || strcmp(v, "write") == 0) {
                next_rule.dir_mask = GARNET_DMAR_DIR_WRITE;
            } else if (strcmp(v, "rw") == 0) {
                next_rule.dir_mask = GARNET_DMAR_DIR_RW;
            } else {
                error_setg(errp, "garnet-rdna4: invalid dmar-fault dir '%s'", v);
                return;
            }
        } else if (strcmp(k, "count") == 0) {
            uint64_t cnt = 0u;
            if (!parse_u64_strict(v, &cnt) || cnt > UINT32_MAX) {
                error_setg(errp, "garnet-rdna4: invalid dmar-fault count '%s'", v);
                return;
            }
            next_rule.continuous = (cnt == 0u);
            next_rule.remaining = (uint32_t)cnt;
        } else if (strcmp(k, "kind") == 0) {
            if (strcmp(v, "unmapped") == 0) {
                next_rule.trap_code = RDNA4_TRAP_IOMMU_UNMAPPED;
            } else if (strcmp(v, "uaf") == 0) {
                next_rule.trap_code = RDNA4_TRAP_IOMMU_UAF;
            } else if (strcmp(v, "perm") == 0) {
                next_rule.trap_code = RDNA4_TRAP_IOMMU_PERM;
            } else if (strcmp(v, "cross-domain") == 0) {
                next_rule.trap_code = RDNA4_TRAP_IOMMU_CROSS_DOMAIN;
            } else {
                error_setg(errp, "garnet-rdna4: invalid dmar-fault kind '%s'", v);
                return;
            }
        } else {
            error_setg(errp, "garnet-rdna4: unknown dmar-fault key '%s'", k);
            return;
        }
        cur = comma ? (comma + 1) : NULL;
    }

    s->dmar_inject = next_rule;
}

static char *garnet_prop_get_dmar_status(Object *obj, Error **errp) {
    (void)errp;
    GarnetRdna4State *s = GARNET_RDNA4(obj);
    const GarnetDmarDiag *d = &s->dmar_diag;
    return g_strdup_printf(
        "faults=%llu,injected=%llu,reads=%llu,writes=%llu,last_reason=%s,"
        "last_domain=%u,last_iova=0x%llx,last_len=%llu,last_write=%u",
        (unsigned long long)d->fault_count,
        (unsigned long long)d->injected_hits,
        (unsigned long long)d->dma_reads,
        (unsigned long long)d->dma_writes,
        dmar_fault_kind_name(d->last_reason),
        d->last_domain,
        (unsigned long long)d->last_iova,
        (unsigned long long)d->last_len,
        d->last_is_write ? 1u : 0u);
}

static void attach_default_sku_sinks(GarnetRdna4State *s) {
    const rdna4_edid_spec_t dp_spec = {
        .mfg_id = 0x1E6Du,
        .product_code = 0x5B99u,
        .serial_number = 0x1001u,
        .monitor_name = "GARNET-QEMU-DP",
        .width = 2560u,
        .height = 1440u,
        .refresh_hz = 120u,
        .pixel_clock_khz = 497750u,
        .bpc = 10u,
        .total_blocks = 2u,
        .hdr10 = true,
        .vrr = true,
        .vrr_min_hz = 48u,
        .vrr_max_hz = 120u,
        .dsc_12 = true,
    };
    const rdna4_edid_spec_t hdmi_spec = {
        .mfg_id = 0x1E6Du,
        .product_code = 0x5C01u,
        .serial_number = 0x2001u,
        .monitor_name = "GARNET-QEMU-HDMI",
        .width = 3840u,
        .height = 2160u,
        .refresh_hz = 120u,
        .pixel_clock_khz = 1188000u,
        .bpc = 10u,
        .total_blocks = 2u,
        .hdr10 = true,
        .vrr = true,
        .vrr_min_hz = 48u,
        .vrr_max_hz = 120u,
        .max_frl_rate = RDNA4_FRL_4X12,
    };

    const uint32_t dp_ports = s->emu.sku->dp_port_count;
    const uint32_t hdmi_ports = s->emu.sku->hdmi_port_count;
    uint32_t port = 0u;
    for (uint32_t i = 0u; i < dp_ports && port < RDNA4_DCN_MAX_PORTS; ++i, ++port) {
        (void)rdna4_dcn4_attach_sink(&s->emu.dcn, port, RDNA4_PORT_DP_SST, &dp_spec, RDNA4_FRL_NONE);
    }
    for (uint32_t i = 0u; i < hdmi_ports && port < RDNA4_DCN_MAX_PORTS; ++i, ++port) {
        (void)rdna4_dcn4_attach_sink(&s->emu.dcn, port, RDNA4_PORT_HDMI_FRL, &hdmi_spec, RDNA4_FRL_4X12);
    }
}

/* ---- Function 0 Lifecycle ---- */
static void garnet_rdna4_instance_init(Object *obj) {
    GarnetRdna4State *s = GARNET_RDNA4(obj);
#ifdef GARNET_QEMU_CI_MOCK
    obj->type_name = TYPE_GARNET_RDNA4;
#endif
    s->prop_dmar_strict = true;
    s->prop_s3_vram_loss = true;
    s->prop_s3_vram_poison = 0xDEADBEEFu;
    s->prop_attach_default_sinks = true;
    s->props_initialized = true;
}

static void garnet_rdna4_realize(PCIDevice *pdev, Error **errp) {
    GarnetRdna4State *s = GARNET_RDNA4(pdev);
    apply_default_props_if_unset(s);
#ifdef GARNET_QEMU_CI_MOCK
    OBJECT(pdev)->type_name = TYPE_GARNET_RDNA4;
#endif

    rdna4_sku_id_t sku = RDNA4_SKU_NAVI48_16G_FULL_BAR;
    if (!resolve_sku_profile(s->prop_sku, s->prop_bar, &sku, errp)) {
        return;
    }

    memset(&s->dmar_diag, 0, sizeof(s->dmar_diag));
    memset(&s->dmar_inject, 0, sizeof(s->dmar_inject));

    const rdna4_host_dma_ops_t dma_ops = {
        .ctx = s,
        .dma_read = qemu_dma_read_cb,
        .dma_write = qemu_dma_write_cb,
        .raise_irq = qemu_raise_irq_cb,
    };
    if (!rdna4_emu_init(&s->emu, sku, &dma_ops)) {
        error_setg(errp, "garnet-rdna4: rdna4_emu_init failed for sku %d", (int)sku);
        return;
    }

    if (s->prop_attach_default_sinks) {
        attach_default_sku_sinks(s);
    }

    /* Program SKU-accurate PCI identity & subsystem IDs into QEMU config space */
    pci_config_set_vendor_id(pdev->config, s->emu.sku->vendor_id);
    pci_config_set_device_id(pdev->config, s->emu.sku->device_id);
    pci_config_set_revision(pdev->config, s->emu.sku->rev_id);
    pci_config_set_class(pdev->config, PCI_CLASS_DISPLAY_VGA);
    pci_set_word(pdev->config + PCI_SUBSYSTEM_VENDOR_ID, s->emu.sku->subsys_vendor_id);
    pci_set_word(pdev->config + PCI_SUBSYSTEM_ID, s->emu.sku->subsys_device_id);
#ifdef GARNET_QEMU_CI_MOCK
    pdev->vendor_id = s->emu.sku->vendor_id;
    pdev->device_id = s->emu.sku->device_id;
    pdev->revision = s->emu.sku->rev_id;
    pdev->class_id = PCI_CLASS_DISPLAY_VGA;
    pci_set_word(pdev->config + PCI_COMMAND,
                 PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    pci_set_byte(pdev->config + PCI_HEADER_TYPE, PCI_HEADER_TYPE_MULTI_FUNCTION);
    memcpy(pdev->config + PCI_BASE_ADDRESS_0, s->emu.pci.cfg + PCI_BASE_ADDRESS_0, 24u);
#endif

    memory_region_init_io(&s->bar0_vram, OBJECT(s), &garnet_bar0_ops, s,
                          "garnet-rdna4-vram", s->emu.pci.bar0_active_size);
    pci_register_bar(pdev, 0,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->bar0_vram);

    memory_region_init_io(&s->bar2_doorbell, OBJECT(s), &garnet_bar2_ops, s,
                          "garnet-rdna4-doorbell", s->emu.sku->bar2_doorbell_bytes);
    pci_register_bar(pdev, 2,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->bar2_doorbell);

    memory_region_init_io(&s->bar5_mmio, OBJECT(s), &garnet_bar5_ops, s,
                          "garnet-rdna4-mmio", s->emu.sku->bar5_mmio_bytes);
    pci_register_bar(pdev, 5, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar5_mmio);

    /* Expose clean-room synthetic AtomBIOS / VBIOS Option ROM unless overridden via romfile= */
    if (!pdev->romfile) {
        memory_region_init_io(&s->rom_bar, OBJECT(s), &garnet_rom_ops, s,
                              "garnet-rdna4-rom", RDNA4_VBIOS_ROM_SIZE);
        pci_register_bar(pdev, PCI_ROM_SLOT, 0, &s->rom_bar);
    }

    if (msi_init(pdev, RDNA4_PCI_CAP_MSI_OFF, 1u, true, false, errp) < 0) {
        rdna4_emu_destroy(&s->emu);
        return;
    }

    /* Link capability chain: 0x34 -> 0x50 (PM) -> 0x68 (MSI) -> 0x80 (PCIe) -> 0x00 */
    pci_set_byte(pdev->config + PCI_CAPABILITY_LIST, RDNA4_PCI_CAP_PM_OFF);
    pci_set_byte(pdev->config + RDNA4_PCI_CAP_MSI_OFF + 1u, RDNA4_PCI_CAP_PCIE_OFF);

    /* Register live QMP/HMP control properties (qom-set / qom-get) */
    object_property_add_str(OBJECT(pdev), "hpd-event",
                            garnet_prop_get_hpd_event, garnet_prop_set_hpd_event);
    object_property_add_str(OBJECT(pdev), "s3-state",
                            garnet_prop_get_s3_state, garnet_prop_set_s3_state);
    object_property_add_str(OBJECT(pdev), "dmar-fault",
                            garnet_prop_get_dmar_fault, garnet_prop_set_dmar_fault);
    object_property_add_str(OBJECT(pdev), "dmar-status",
                            garnet_prop_get_dmar_status, NULL);
}

static void garnet_rdna4_exit(PCIDevice *pdev) {
    GarnetRdna4State *s = GARNET_RDNA4(pdev);
    s->hdau_peer = NULL;
    msi_uninit(pdev);
    rdna4_emu_destroy(&s->emu);
}

static void garnet_rdna4_reset(DeviceState *dev) {
    GarnetRdna4State *s = GARNET_RDNA4(dev);
    rdna4_emu_reset(&s->emu);
    garnet_sync_bar0_region_size(s);
}

#ifdef GARNET_QEMU_PRE_92
static Property garnet_rdna4_props[] = {
#else
static const Property garnet_rdna4_props[] = {
#endif
    DEFINE_PROP_STRING("sku", GarnetRdna4State, prop_sku),
    DEFINE_PROP_STRING("bar", GarnetRdna4State, prop_bar),
    DEFINE_PROP_BOOL("dmar-strict", GarnetRdna4State, prop_dmar_strict, true),
    DEFINE_PROP_BOOL("s3-vram-loss", GarnetRdna4State, prop_s3_vram_loss, true),
    DEFINE_PROP_UINT32("s3-vram-poison", GarnetRdna4State, prop_s3_vram_poison, 0xDEADBEEFu),
    DEFINE_PROP_BOOL("attach-default-sinks", GarnetRdna4State, prop_attach_default_sinks, true),
#ifdef DEFINE_PROP_END_OF_LIST
    DEFINE_PROP_END_OF_LIST(),
#endif
};

#ifdef GARNET_QEMU_PRE_10
static void garnet_rdna4_class_init(ObjectClass *klass, void *data) {
#else
static void garnet_rdna4_class_init(ObjectClass *klass, const void *data) {
#endif
    (void)data;
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    k->realize = garnet_rdna4_realize;
    k->exit = garnet_rdna4_exit;
    k->config_read = garnet_pci_cfg_read;
    k->config_write = garnet_pci_cfg_write;
    k->vendor_id = RDNA4_PCI_VENDOR_AMD;
    k->device_id = RDNA4_PCI_DEV_NAVI48_XT;
    k->revision = RDNA4_PCI_REV_C0;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
#ifdef GARNET_QEMU_PRE_91
    dc->reset = garnet_rdna4_reset;
#else
    device_class_set_legacy_reset(dc, garnet_rdna4_reset);
#endif
    device_class_set_props(dc, garnet_rdna4_props);
}

static const TypeInfo garnet_rdna4_type_info = {
    .name = TYPE_GARNET_RDNA4,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(GarnetRdna4State),
    .instance_init = garnet_rdna4_instance_init,
    .class_init = garnet_rdna4_class_init,
};

/* ---- Function 1: Companion GarnetHDAU (1002:ab40) ---- */
static uint64_t garnet_hdau_bar0_read(void *opaque, uint64_t addr, unsigned size) {
    GarnetHdauState *h = (GarnetHdauState *)opaque;
    if (!h->emu || h->emu->in_d3cold) {
        return all_ones_for_len((int)size);
    }
    return rdna4_emu_hdau_bar0_read(h->emu, addr, size);
}

static void garnet_hdau_bar0_write(void *opaque, uint64_t addr, uint64_t data, unsigned size) {
    GarnetHdauState *h = (GarnetHdauState *)opaque;
    if (!h->emu || h->emu->in_d3cold) return;
    rdna4_emu_hdau_bar0_write(h->emu, addr, data, size);
}

static const MemoryRegionOps garnet_hdau_bar0_ops = {
    .read = garnet_hdau_bar0_read,
    .write = garnet_hdau_bar0_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint32_t garnet_hdau_cfg_read(PCIDevice *d, uint32_t addr, int len) {
    GarnetHdauState *h = GARNET_HDAU(d);
    if (!h->emu || h->emu->in_d3cold) {
        return all_ones_for_len(len);
    }
    if (addr >= RDNA4_HDA_PM_CAP_OFF && addr < RDNA4_HDA_PM_CAP_OFF + 8u) {
        return rdna4_emu_pci_cfg_read(h->emu, 1u, addr, (uint32_t)len);
    }
    return pci_default_read_config(d, addr, len);
}

static void garnet_hdau_cfg_write(PCIDevice *d, uint32_t addr, uint32_t val, int len) {
    GarnetHdauState *h = GARNET_HDAU(d);
    if (!h->emu || h->emu->in_d3cold) return;
    pci_default_write_config(d, addr, val, len);
    rdna4_emu_pci_cfg_write(h->emu, 1u, addr, (uint32_t)len, val);
}

static void garnet_hdau_instance_init(Object *obj) {
#ifdef GARNET_QEMU_CI_MOCK
    obj->type_name = TYPE_GARNET_HDAU;
#else
    (void)obj;
#endif
}

static void garnet_hdau_realize(PCIDevice *pdev, Error **errp) {
    GarnetHdauState *h = GARNET_HDAU(pdev);
#ifdef GARNET_QEMU_CI_MOCK
    OBJECT(pdev)->type_name = TYPE_GARNET_HDAU;
#endif

    if (!h->gpu_peer) {
        PCIDevice *fn0 = pci_get_function_0(pdev);
        if (fn0) {
            Object *cast = object_dynamic_cast(OBJECT(fn0), TYPE_GARNET_RDNA4);
            if (cast) {
                h->gpu_peer = GARNET_RDNA4(cast);
            }
        }
    }
    if (!h->gpu_peer) {
        error_setg(errp,
                   "garnet-hdau: requires a companion garnet-rdna4 device at Function 0 of the same PCI slot");
        return;
    }

    h->emu = &h->gpu_peer->emu;
    h->gpu_peer->hdau_peer = pdev;

    pci_config_set_vendor_id(pdev->config, RDNA4_PCI_VENDOR_AMD);
    pci_config_set_device_id(pdev->config, RDNA4_PCI_DEV_HDAU);
    pci_config_set_revision(pdev->config, 0x00u);
    pci_config_set_class(pdev->config, PCI_CLASS_MULTIMEDIA_AUDIO);
#ifdef GARNET_QEMU_CI_MOCK
    pdev->vendor_id = RDNA4_PCI_VENDOR_AMD;
    pdev->device_id = RDNA4_PCI_DEV_HDAU;
    pdev->revision = 0x00u;
    pdev->class_id = PCI_CLASS_MULTIMEDIA_AUDIO;
    pci_set_word(pdev->config + PCI_COMMAND, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
#endif

    memory_region_init_io(&h->bar0_hda, OBJECT(h), &garnet_hdau_bar0_ops, h,
                          "garnet-hdau-mmio", 16384u);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &h->bar0_hda);

    /* Seed PM cap at 0x50 before msi_init so cap list chains 0x34 -> 0x60 (MSI) -> 0x50 (PM) -> 0x00 */
    pci_set_byte(pdev->config + PCI_CAPABILITY_LIST, RDNA4_HDA_PM_CAP_OFF);
    if (msi_init(pdev, 0x60u, 1u, true, false, errp) < 0) {
        h->gpu_peer->hdau_peer = NULL;
        h->emu = NULL;
        return;
    }
}

static void garnet_hdau_exit(PCIDevice *pdev) {
    GarnetHdauState *h = GARNET_HDAU(pdev);
    if (h->gpu_peer && h->gpu_peer->hdau_peer == pdev) {
        h->gpu_peer->hdau_peer = NULL;
    }
    h->emu = NULL;
    msi_uninit(pdev);
}

static void garnet_hdau_reset(DeviceState *dev) {
    GarnetHdauState *h = GARNET_HDAU(dev);
    if (h->emu) {
        rdna4_vcn5_hdau_reset(&h->emu->vcn_hdau);
    }
}

#ifdef GARNET_QEMU_PRE_10
static void garnet_hdau_class_init(ObjectClass *klass, void *data) {
#else
static void garnet_hdau_class_init(ObjectClass *klass, const void *data) {
#endif
    (void)data;
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    k->realize = garnet_hdau_realize;
    k->exit = garnet_hdau_exit;
    k->config_read = garnet_hdau_cfg_read;
    k->config_write = garnet_hdau_cfg_write;
    k->vendor_id = RDNA4_PCI_VENDOR_AMD;
    k->device_id = RDNA4_PCI_DEV_HDAU;
    k->revision = 0x00u;
    k->class_id = PCI_CLASS_MULTIMEDIA_AUDIO;
#ifdef GARNET_QEMU_PRE_91
    dc->reset = garnet_hdau_reset;
#else
    device_class_set_legacy_reset(dc, garnet_hdau_reset);
#endif
}

static const TypeInfo garnet_hdau_type_info = {
    .name = TYPE_GARNET_HDAU,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(GarnetHdauState),
    .instance_init = garnet_hdau_instance_init,
    .class_init = garnet_hdau_class_init,
};

static void garnet_rdna4_register_types(void) {
    type_register_static(&garnet_rdna4_type_info);
    type_register_static(&garnet_hdau_type_info);
}

type_init(garnet_rdna4_register_types)

#ifdef GARNET_QEMU_CI_MOCK
/* ---- Mock Inspection API for Standalone Linux ASan+UBSan Test Suite ---- */
const TypeInfo *garnet_rdna4_get_type_info(void) {
    return &garnet_rdna4_type_info;
}

const TypeInfo *garnet_hdau_get_type_info(void) {
    return &garnet_hdau_type_info;
}

PCIDevice *garnet_rdna4_mock_alloc(void) {
    GarnetRdna4State *s = (GarnetRdna4State *)calloc(1u, sizeof(GarnetRdna4State));
    if (!s) return NULL;
    garnet_rdna4_instance_init(OBJECT(s));
    return &s->parent_obj;
}

PCIDevice *garnet_hdau_mock_alloc(void) {
    GarnetHdauState *h = (GarnetHdauState *)calloc(1u, sizeof(GarnetHdauState));
    if (!h) return NULL;
    garnet_hdau_instance_init(OBJECT(h));
    return &h->parent_obj;
}

void garnet_qemu_mock_free(PCIDevice *pdev) {
    if (!pdev) return;
    if (OBJECT(pdev)->type_name && strcmp(OBJECT(pdev)->type_name, TYPE_GARNET_RDNA4) == 0) {
        GarnetRdna4State *s = GARNET_RDNA4(pdev);
        free(s->mock_sku_owned);
        free(s->mock_bar_owned);
        s->mock_sku_owned = NULL;
        s->mock_bar_owned = NULL;
    }
    free(pdev);
}

void garnet_rdna4_mock_set_props(PCIDevice *gpu_pdev,
                                 const char *sku,
                                 const char *bar,
                                 bool dmar_strict,
                                 bool s3_vram_loss,
                                 uint32_t s3_vram_poison,
                                 bool attach_default_sinks) {
    if (!gpu_pdev) return;
    GarnetRdna4State *s = GARNET_RDNA4(gpu_pdev);
    free(s->mock_sku_owned);
    free(s->mock_bar_owned);
    s->mock_sku_owned = sku ? g_strdup(sku) : NULL;
    s->mock_bar_owned = bar ? g_strdup(bar) : NULL;
    s->prop_sku = s->mock_sku_owned;
    s->prop_bar = s->mock_bar_owned;
    s->prop_dmar_strict = dmar_strict;
    s->prop_s3_vram_loss = s3_vram_loss;
    s->prop_s3_vram_poison = s3_vram_poison;
    s->prop_attach_default_sinks = attach_default_sinks;
    s->props_initialized = true;
}

void garnet_hdau_mock_set_gpu_peer(PCIDevice *hdau_pdev, PCIDevice *gpu_pdev) {
    if (!hdau_pdev) return;
    GarnetHdauState *h = GARNET_HDAU(hdau_pdev);
    h->gpu_peer = gpu_pdev ? GARNET_RDNA4(gpu_pdev) : NULL;
}

rdna4_emu_device_t *garnet_rdna4_mock_get_emu(PCIDevice *gpu_pdev) {
    if (!gpu_pdev) return NULL;
    return &GARNET_RDNA4(gpu_pdev)->emu;
}

const GarnetDmarDiag *garnet_rdna4_mock_get_dmar_diag(const PCIDevice *gpu_pdev) {
    if (!gpu_pdev) return NULL;
    return &((const GarnetRdna4State *)gpu_pdev)->dmar_diag;
}

PCIDevice *garnet_rdna4_mock_get_hdau_peer(const PCIDevice *gpu_pdev) {
    if (!gpu_pdev) return NULL;
    return ((const GarnetRdna4State *)gpu_pdev)->hdau_peer;
}

/* Self-contained CI verification entry point invoked by tools/emu/rdna4 test_emu_core */
int garnet_qemu_mock_selftest(void) {
    ObjectClass gpu_cls;
    ObjectClass hda_cls;
    memset(&gpu_cls, 0, sizeof(gpu_cls));
    memset(&hda_cls, 0, sizeof(hda_cls));
    garnet_rdna4_class_init(&gpu_cls, NULL);
    garnet_hdau_class_init(&hda_cls, NULL);
    garnet_rdna4_register_types();

    GarnetRdna4State gpu;
    GarnetHdauState hda;
    memset(&gpu, 0, sizeof(gpu));
    memset(&hda, 0, sizeof(hda));
    garnet_rdna4_instance_init(OBJECT(&gpu));
    garnet_hdau_instance_init(OBJECT(&hda));

    char sku_name[] = "navi48-fullbar";
    gpu.prop_sku = sku_name;
    hda.parent_obj.mock_fn0_peer = &gpu.parent_obj;

    Error *err = NULL;
    gpu_cls.pci_class.realize(&gpu.parent_obj, &err);
    if (err) { error_free(err); return 10; }
    hda_cls.pci_class.realize(&hda.parent_obj, &err);
    if (err) { error_free(err); return 11; }

    /* Verify PCI DIDs on both Function 0 and Function 1 */
    const uint32_t gpu_id = gpu_cls.pci_class.config_read(&gpu.parent_obj, 0x00u, 4);
    const uint32_t hda_id = hda_cls.pci_class.config_read(&hda.parent_obj, 0x00u, 4);
    if (gpu_id != 0x75501002u || hda_id != 0xAB401002u) {
        return 1;
    }

    /* Verify BAR0 VRAM write/read, BAR5 MMIO dispatch, and Expansion ROM signature */
    gpu.bar0_vram.ops->write(&gpu, 0x1000u, 0xCAFEBABE12345678ULL, 8u);
    const uint64_t rd0 = gpu.bar0_vram.ops->read(&gpu, 0x1000u, 8u);
    if (rd0 != 0xCAFEBABE12345678ULL) {
        return 2;
    }
    const uint64_t mem_mb = gpu.bar5_mmio.ops->read(&gpu, (uint64_t)RDNA4_REG_RCC_CONFIG_MEMSIZE * 4u, 4u);
    if (mem_mb != 16384u) {
        return 3;
    }
    const uint64_t rom_sig = gpu.rom_bar.ops->read(&gpu, 0x00u, 2u);
    if (rom_sig != 0xAA55u) {
        return 5;
    }

    /* Verify Function 1 HDA BAR0 GCAP read */
    const uint64_t gcap = hda.bar0_hda.ops->read(&hda, RDNA4_HDA_REG_GCAP, 2u);
    if (gcap != 0x4401u) {
        return 4;
    }

    /* Verify reset & clean teardown */
    gpu_cls.pci_class.parent_class.reset(&gpu.parent_obj.parent_obj);
    hda_cls.pci_class.exit(&hda.parent_obj);
    gpu_cls.pci_class.exit(&gpu.parent_obj);
    return 0;
}
#endif
