/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet_rdna4_qemu.c: Standard QEMU PCIe device plugin shell exposing:
 *   - Function 0: `-device garnet-rdna4,sku=navi44|navi48|navi48-pro,bar=full|small`
 *   - Function 1: `-device garnet-hdau` (1002:ab40) with independent AddressSpace/IOMMU
 *
 * Delegates 100% of register, VRAM, GPUVM, MES, DCN 4.01, VCN 5.0, and HDAU
 * behavior to the pure-C core under tools/emu/rdna4/.
 */

#ifdef GARNET_QEMU_CI_MOCK
#include "qemu_ci_mock.h"
#else
#include "qemu/osdep.h"
#include "exec/memory.h"
#include "hw/pci/msi.h"
#include "hw/pci/pci_device.h"
#include "hw/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/module.h"
#endif

#include <string.h>

#include "rdna4_emu_device.h"

#define TYPE_GARNET_RDNA4 "garnet-rdna4"
#define TYPE_GARNET_HDAU  "garnet-hdau"

OBJECT_DECLARE_SIMPLE_TYPE(GarnetRdna4State, GARNET_RDNA4)
OBJECT_DECLARE_SIMPLE_TYPE(GarnetHdauState, GARNET_HDAU)

struct GarnetRdna4State {
    PCIDevice          parent_obj;
    char              *prop_sku;
    char              *prop_bar;
    MemoryRegion       bar0_vram;
    MemoryRegion       bar2_doorbell;
    MemoryRegion       bar5_mmio;
    rdna4_emu_device_t emu;
    PCIDevice         *hdau_peer; /* Optional companion Function 1 PCIDevice */
};

struct GarnetHdauState {
    PCIDevice          parent_obj;
    MemoryRegion       bar0_hda;
    GarnetRdna4State  *gpu_peer;
    rdna4_emu_device_t *emu;
};

/* ---- SKU / BAR Property Resolution ---- */
static rdna4_sku_id_t resolve_sku_profile(const char *sku_str, const char *bar_str) {
    const bool small = (bar_str != NULL && strcmp(bar_str, "small") == 0);
    if (sku_str != NULL && strcmp(sku_str, "navi44") == 0) {
        return small ? RDNA4_SKU_NAVI44_SMALL_BAR : RDNA4_SKU_NAVI44_FULL_BAR;
    }
    if (sku_str != NULL && strcmp(sku_str, "navi48-pro") == 0) {
        return small ? RDNA4_SKU_NAVI48_32G_SMALL_BAR : RDNA4_SKU_NAVI48_32G_FULL_BAR;
    }
    return small ? RDNA4_SKU_NAVI48_16G_SMALL_BAR : RDNA4_SKU_NAVI48_16G_FULL_BAR;
}

/* ---- QEMU AddressSpace / intel-iommu DMA Bridge ----
 * Domain 0 (GPU Func 0) routes through GarnetRdna4State's PCIDevice AddressSpace.
 * Domain 1 (GarnetHDAU Func 1) routes through GarnetHdauState's own PCIDevice
 * AddressSpace so VT-d / intel-iommu enforces strict per-function isolation.
 */
static PCIDevice *select_dma_pci_dev(GarnetRdna4State *s, uint32_t domain_id) {
    if (domain_id == RDNA4_IOMMU_DOMAIN_HDAU) {
        return s->hdau_peer;
    }
    return &s->parent_obj;
}

static bool qemu_dma_read_cb(void *ctx, uint32_t domain_id, uint64_t iova, void *dst, size_t len) {
    GarnetRdna4State *s = (GarnetRdna4State *)ctx;
    PCIDevice *pdev = select_dma_pci_dev(s, domain_id);
    if (!pdev) return false;
    return pci_dma_rw(pdev, iova, dst, (uint64_t)len,
                      DMA_DIRECTION_TO_DEVICE, MEMTXATTRS_UNSPECIFIED) == MEMTX_OK;
}

static bool qemu_dma_write_cb(void *ctx, uint32_t domain_id, uint64_t iova, const void *src, size_t len) {
    GarnetRdna4State *s = (GarnetRdna4State *)ctx;
    PCIDevice *pdev = select_dma_pci_dev(s, domain_id);
    if (!pdev) return false;
    return pci_dma_rw(pdev, iova, (void *)src, (uint64_t)len,
                      DMA_DIRECTION_FROM_DEVICE, MEMTXATTRS_UNSPECIFIED) == MEMTX_OK;
}

static void qemu_raise_irq_cb(void *ctx, uint32_t func, uint32_t vector, uint32_t src_id) {
    (void)src_id;
    GarnetRdna4State *s = (GarnetRdna4State *)ctx;
    PCIDevice *pdev = (func == 1u && s->hdau_peer) ? s->hdau_peer : &s->parent_obj;
    msi_notify(pdev, vector);
}

/* ---- Function 0 BAR0 (VRAM), BAR2 (Doorbell), BAR5 (MMIO) Callbacks ---- */
static uint64_t garnet_bar0_read(void *opaque, uint64_t addr, unsigned size) {
    GarnetRdna4State *s = (GarnetRdna4State *)opaque;
    uint64_t val = 0u;
    if (size > sizeof(val)) size = sizeof(val);
    (void)rdna4_emu_bar0_read(&s->emu, addr, &val, size);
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
    (void)opaque; (void)addr; (void)size;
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

static uint32_t garnet_pci_cfg_read(PCIDevice *d, uint32_t addr, int len) {
    GarnetRdna4State *s = (GarnetRdna4State *)d;
    return rdna4_emu_pci_cfg_read(&s->emu, 0u, addr, (uint32_t)len);
}

static void garnet_pci_cfg_write(PCIDevice *d, uint32_t addr, uint32_t val, int len) {
    GarnetRdna4State *s = (GarnetRdna4State *)d;
    rdna4_emu_pci_cfg_write(&s->emu, 0u, addr, (uint32_t)len, val);
}

static void garnet_rdna4_realize(PCIDevice *pdev, Error **errp) {
    GarnetRdna4State *s = (GarnetRdna4State *)pdev;
    const rdna4_sku_id_t sku = resolve_sku_profile(s->prop_sku, s->prop_bar);

    const rdna4_host_dma_ops_t dma_ops = {
        .ctx = s,
        .dma_read = qemu_dma_read_cb,
        .dma_write = qemu_dma_write_cb,
        .raise_irq = qemu_raise_irq_cb,
    };
    if (!rdna4_emu_init(&s->emu, sku, &dma_ops)) {
        return;
    }

    memory_region_init_io(&s->bar0_vram, (Object *)s, &garnet_bar0_ops, s,
                          "garnet-rdna4-vram", s->emu.pci.bar0_active_size);
    pci_register_bar(pdev, 0,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->bar0_vram);

    memory_region_init_io(&s->bar2_doorbell, (Object *)s, &garnet_bar2_ops, s,
                          "garnet-rdna4-doorbell", s->emu.sku->bar2_doorbell_bytes);
    pci_register_bar(pdev, 2,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->bar2_doorbell);

    memory_region_init_io(&s->bar5_mmio, (Object *)s, &garnet_bar5_ops, s,
                          "garnet-rdna4-mmio", s->emu.sku->bar5_mmio_bytes);
    pci_register_bar(pdev, 5, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar5_mmio);

    (void)msi_init(pdev, RDNA4_PCI_CAP_MSI_OFF, 1u, true, false, errp);
}

static void garnet_rdna4_exit(PCIDevice *pdev) {
    GarnetRdna4State *s = (GarnetRdna4State *)pdev;
    msi_uninit(pdev);
    rdna4_emu_destroy(&s->emu);
}

static void garnet_rdna4_reset(DeviceState *dev) {
    GarnetRdna4State *s = (GarnetRdna4State *)dev;
    rdna4_emu_reset(&s->emu);
}

static const Property garnet_rdna4_props[] = {
    DEFINE_PROP_STRING("sku", GarnetRdna4State, prop_sku),
    DEFINE_PROP_STRING("bar", GarnetRdna4State, prop_bar),
    DEFINE_PROP_END_OF_LIST(),
};

static void garnet_rdna4_class_init(ObjectClass *klass, void *data) {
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
    dc->reset = garnet_rdna4_reset;
    device_class_set_props(dc, garnet_rdna4_props);
}

static const TypeInfo garnet_rdna4_type_info = {
    .name = TYPE_GARNET_RDNA4,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(GarnetRdna4State),
    .class_init = garnet_rdna4_class_init,
};

/* ---- Function 1: Companion GarnetHDAU (1002:ab40) ---- */
static uint64_t garnet_hdau_bar0_read(void *opaque, uint64_t addr, unsigned size) {
    GarnetHdauState *h = (GarnetHdauState *)opaque;
    if (!h->emu) return 0xFFFFFFFFu;
    return rdna4_emu_hdau_bar0_read(h->emu, addr, size);
}

static void garnet_hdau_bar0_write(void *opaque, uint64_t addr, uint64_t data, unsigned size) {
    GarnetHdauState *h = (GarnetHdauState *)opaque;
    if (!h->emu) return;
    rdna4_emu_hdau_bar0_write(h->emu, addr, data, size);
}

static const MemoryRegionOps garnet_hdau_bar0_ops = {
    .read = garnet_hdau_bar0_read,
    .write = garnet_hdau_bar0_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint32_t garnet_hdau_cfg_read(PCIDevice *d, uint32_t addr, int len) {
    GarnetHdauState *h = (GarnetHdauState *)d;
    if (!h->emu) return 0xFFFFFFFFu;
    return rdna4_emu_pci_cfg_read(h->emu, 1u, addr, (uint32_t)len);
}

static void garnet_hdau_cfg_write(PCIDevice *d, uint32_t addr, uint32_t val, int len) {
    GarnetHdauState *h = (GarnetHdauState *)d;
    if (!h->emu) return;
    rdna4_emu_pci_cfg_write(h->emu, 1u, addr, (uint32_t)len, val);
}

static void garnet_hdau_realize(PCIDevice *pdev, Error **errp) {
    GarnetHdauState *h = (GarnetHdauState *)pdev;
    if (h->gpu_peer) {
        h->emu = &h->gpu_peer->emu;
        h->gpu_peer->hdau_peer = pdev;
    }
    memory_region_init_io(&h->bar0_hda, (Object *)h, &garnet_hdau_bar0_ops, h,
                          "garnet-hdau-mmio", 16384u);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &h->bar0_hda);
    (void)msi_init(pdev, 0x60u, 1u, true, false, errp);
}

static void garnet_hdau_exit(PCIDevice *pdev) {
    msi_uninit(pdev);
}

static void garnet_hdau_class_init(ObjectClass *klass, void *data) {
    (void)data;
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    k->realize = garnet_hdau_realize;
    k->exit = garnet_hdau_exit;
    k->config_read = garnet_hdau_cfg_read;
    k->config_write = garnet_hdau_cfg_write;
    k->vendor_id = RDNA4_PCI_VENDOR_AMD;
    k->device_id = RDNA4_PCI_DEV_HDAU;
    k->revision = 0x00u;
    k->class_id = PCI_CLASS_MULTIMEDIA_AUDIO;
}

static const TypeInfo garnet_hdau_type_info = {
    .name = TYPE_GARNET_HDAU,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(GarnetHdauState),
    .class_init = garnet_hdau_class_init,
};

static void garnet_rdna4_register_types(void) {
    type_register_static(&garnet_rdna4_type_info);
    type_register_static(&garnet_hdau_type_info);
}

type_init(garnet_rdna4_register_types)

#ifdef GARNET_QEMU_CI_MOCK
/* Self-contained CI verification entry point exercising the QEMU wrapper shell */
int garnet_qemu_mock_selftest(void);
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

    char sku_name[] = "navi48";
    char bar_name[] = "full";
    gpu.prop_sku = sku_name;
    gpu.prop_bar = bar_name;
    hda.gpu_peer = &gpu;

    Error *err = NULL;
    gpu_cls.pci_class.realize(&gpu.parent_obj, &err);
    hda_cls.pci_class.realize(&hda.parent_obj, &err);

    /* Verify PCI DIDs on both Function 0 and Function 1 */
    const uint32_t gpu_id = gpu_cls.pci_class.config_read(&gpu.parent_obj, 0x00u, 4);
    const uint32_t hda_id = hda_cls.pci_class.config_read(&hda.parent_obj, 0x00u, 4);
    if (gpu_id != 0x75501002u || hda_id != 0xAB401002u) {
        return 1;
    }

    /* Verify BAR0 VRAM write/read and BAR5 MMIO dispatch */
    gpu.bar0_vram.ops->write(&gpu, 0x1000u, 0xCAFEBABE12345678ULL, 8u);
    const uint64_t rd0 = gpu.bar0_vram.ops->read(&gpu, 0x1000u, 8u);
    if (rd0 != 0xCAFEBABE12345678ULL) {
        return 2;
    }
    const uint64_t mem_mb = gpu.bar5_mmio.ops->read(&gpu, (uint64_t)RDNA4_REG_RCC_CONFIG_MEMSIZE * 4u, 4u);
    if (mem_mb != 16384u) {
        return 3;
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
