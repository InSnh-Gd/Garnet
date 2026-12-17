/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_qemu_device.c: Standalone Linux ASan+UBSan smoke suite for the QEMU
 * PCIe device wrapper (garnet_rdna4_qemu.c + qemu_ci_mock.h).
 *
 * Covers:
 *   1. All SKU profiles (navi44/navi48/navi48-pro x fullbar/smallbar), PCIe
 *      config space, BAR0/BAR2/BAR5/ROM sizing probes, VBIOS ROM checksum,
 *      ReBAR dynamic BAR0 resize, and fail-closed property validation.
 *   2. BAR0 VRAM, BAR2 MES doorbell + 64-bit timeline fence + MSI, and BAR5
 *      MMIO (SMU, GMC, indirect MM_INDEX/MM_DATA) routing.
 *   3. Companion Function 1 GarnetHDAU (1002:ab40) auto-discovery, strict
 *      fail-closed realization without Func 0, HDA CORB/RIRB/SD0 DMA, and
 *      two-domain intel-iommu isolation (Func 0 <-> Func 1 cross-domain traps).
 *   4. intel-iommu AddressSpace DMA translation, unmapped/RO/post-unmap UAF
 *      traps, Bus Master disable gate, and live QOM DMAR fault injection.
 *   5. S3 D3cold -> D0 (QOM trigger & PCI PMCSR D3hot -> D0 reset) with VRAM
 *      eviction/poison verification and cold re-init recovery.
 *   6. Live QOM HPD hotplug disconnect/connect/short-IRQ triggers & validation.
 */
#include "garnet_qemu_mock_api.h"
#include "qemu_ci_mock.h"
#include "rdna4_emu_device.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_tests_run = 0u;
static uint32_t g_tests_passed = 0u;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __func__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    g_tests_run++; \
    fn(); \
    g_tests_passed++; \
    printf("  [PASS] %s\n", #fn); \
} while (0)

typedef struct QemuTestRig {
    ObjectClass    gpu_cls;
    ObjectClass    hda_cls;
    PCIDevice     *gpu;
    PCIDevice     *hda;
    QemuMockIommu  iommu;
    bool           gpu_realized;
    bool           hda_realized;
} QemuTestRig;

static void rig_init_classes(QemuTestRig *rig) {
    memset(rig, 0, sizeof(*rig));
    const TypeInfo *gpu_ti = garnet_rdna4_get_type_info();
    const TypeInfo *hda_ti = garnet_hdau_get_type_info();
    CHECK(gpu_ti && gpu_ti->class_init);
    CHECK(hda_ti && hda_ti->class_init);
    gpu_ti->class_init(&rig->gpu_cls, NULL);
    hda_ti->class_init(&rig->hda_cls, NULL);
    qemu_mock_iommu_init(&rig->iommu);
}

static void rig_setup(QemuTestRig *rig, const char *sku, const char *bar,
                      bool with_hdau, bool attach_sinks) {
    rig_init_classes(rig);
    rig->gpu = garnet_rdna4_mock_alloc();
    CHECK(rig->gpu != NULL);
    garnet_rdna4_mock_set_props(rig->gpu, sku, bar, true, true, 0xDEADBEEFu, attach_sinks);
    qemu_mock_iommu_attach_dev(&rig->iommu, rig->gpu, RDNA4_IOMMU_DOMAIN_GPU);

    Error *err = NULL;
    rig->gpu_cls.pci_class.realize(rig->gpu, &err);
    CHECK(err == NULL);
    rig->gpu_realized = true;

    if (with_hdau) {
        rig->hda = garnet_hdau_mock_alloc();
        CHECK(rig->hda != NULL);
        /* Exercise Function 0 auto-discovery on the multifunction slot */
        rig->hda->mock_fn0_peer = rig->gpu;
        qemu_mock_iommu_attach_dev(&rig->iommu, rig->hda, RDNA4_IOMMU_DOMAIN_HDAU);
        rig->hda_cls.pci_class.realize(rig->hda, &err);
        CHECK(err == NULL);
        rig->hda_realized = true;
    }
}

static void rig_teardown(QemuTestRig *rig) {
    if (rig->hda) {
        if (rig->hda_realized) {
            rig->hda_cls.pci_class.exit(rig->hda);
            rig->hda_realized = false;
        }
        garnet_qemu_mock_free(rig->hda);
        rig->hda = NULL;
    }
    if (rig->gpu) {
        if (rig->gpu_realized) {
            rig->gpu_cls.pci_class.exit(rig->gpu);
            rig->gpu_realized = false;
        }
        garnet_qemu_mock_free(rig->gpu);
        rig->gpu = NULL;
    }
}

static void wr_le32_buf(uint8_t *p, size_t off, uint32_t v) {
    p[off + 0u] = (uint8_t)(v & 0xFFu);
    p[off + 1u] = (uint8_t)((v >> 8) & 0xFFu);
    p[off + 2u] = (uint8_t)((v >> 16) & 0xFFu);
    p[off + 3u] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_le64_buf(uint8_t *p, size_t off, uint64_t v) {
    wr_le32_buf(p, off, (uint32_t)(v & 0xFFFFFFFFu));
    wr_le32_buf(p, off + 4u, (uint32_t)(v >> 32));
}

static uint32_t bar5_read32(QemuTestRig *rig, uint32_t reg_dw) {
    MemoryRegion *mr = rig->gpu->bars[5];
    CHECK(mr && mr->ops && mr->ops->read);
    return (uint32_t)mr->ops->read(mr->opaque, (uint64_t)reg_dw * 4u, 4u);
}

static void bar5_write32(QemuTestRig *rig, uint32_t reg_dw, uint32_t val) {
    MemoryRegion *mr = rig->gpu->bars[5];
    CHECK(mr && mr->ops && mr->ops->write);
    mr->ops->write(mr->opaque, (uint64_t)reg_dw * 4u, val, 4u);
}

static uint64_t probe_bar_size_64(PCIDeviceClass *k, PCIDevice *dev, uint32_t bar_lo_off) {
    const uint32_t orig_lo = k->config_read(dev, bar_lo_off, 4);
    const uint32_t orig_hi = k->config_read(dev, bar_lo_off + 4u, 4);
    k->config_write(dev, bar_lo_off, 0xFFFFFFFFu, 4);
    k->config_write(dev, bar_lo_off + 4u, 0xFFFFFFFFu, 4);
    const uint32_t mask_lo = k->config_read(dev, bar_lo_off, 4) & 0xFFFFFFF0u;
    const uint32_t mask_hi = k->config_read(dev, bar_lo_off + 4u, 4);
    k->config_write(dev, bar_lo_off, orig_lo, 4);
    k->config_write(dev, bar_lo_off + 4u, orig_hi, 4);
    const uint64_t mask = (uint64_t)mask_lo | ((uint64_t)mask_hi << 32);
    return (~mask) + 1ULL;
}

static uint32_t probe_bar_size_32(PCIDeviceClass *k, PCIDevice *dev, uint32_t bar_off, uint32_t mask_bits) {
    const uint32_t orig = k->config_read(dev, bar_off, 4);
    k->config_write(dev, bar_off, 0xFFFFFFFFu, 4);
    const uint32_t mask = k->config_read(dev, bar_off, 4) & mask_bits;
    k->config_write(dev, bar_off, orig, 4);
    return (~mask) + 1u;
}

static void setup_vmid15_4level_pt(rdna4_emu_device_t *emu, uint64_t gpu_va, uint64_t leaf_pte) {
    const uint64_t pdb2_off = 0x00400000ULL;
    const uint64_t pdb1_off = 0x00401000ULL;
    const uint64_t pdb0_off = 0x00402000ULL;
    const uint64_t ptb_off  = 0x00403000ULL;

    const uint32_t i_pdb2 = (uint32_t)((gpu_va >> 39) & 0x1FFu);
    const uint32_t i_pdb1 = (uint32_t)((gpu_va >> 30) & 0x1FFu);
    const uint32_t i_pdb0 = (uint32_t)((gpu_va >> 21) & 0x1FFu);
    const uint32_t i_ptb  = (uint32_t)((gpu_va >> 12) & 0x1FFu);

    const uint64_t pde2 = (RDNA4_VRAM_MC_BASE + pdb1_off) | RDNA4_PTE_VALID;
    const uint64_t pde1 = (RDNA4_VRAM_MC_BASE + pdb0_off) | RDNA4_PTE_VALID;
    const uint64_t pde0 = (RDNA4_VRAM_MC_BASE + ptb_off)  | RDNA4_PTE_VALID;

    CHECK(rdna4_vram_write(&emu->pci, pdb2_off + (uint64_t)i_pdb2 * 8u, &pde2, 8u));
    CHECK(rdna4_vram_write(&emu->pci, pdb1_off + (uint64_t)i_pdb1 * 8u, &pde1, 8u));
    CHECK(rdna4_vram_write(&emu->pci, pdb0_off + (uint64_t)i_pdb0 * 8u, &pde0, 8u));
    CHECK(rdna4_vram_write(&emu->pci, ptb_off  + (uint64_t)i_ptb  * 8u, &leaf_pte, 8u));

    const uint64_t root_mc = RDNA4_VRAM_MC_BASE + pdb2_off;
    rdna4_emu_mmio_write32(emu, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_LO + 15u * 2u, (uint32_t)root_mc);
    rdna4_emu_mmio_write32(emu, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_HI + 15u * 2u, (uint32_t)(root_mc >> 32));
    rdna4_emu_mmio_write32(emu, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_CNTL + 15u, 7u);
    rdna4_emu_mmio_write32(emu, RDNA4_MMHUB_BASE + RDNA4_MMHUB_INV_ENG0_REQ, (1u << 15));
}

/* ---- Test 1: All SKU Profiles, BAR Sizing Probes, ReBAR, VBIOS ROM & Fail-Closed Props ---- */
static void test_all_sku_profiles_bars_and_rom(void) {
    typedef struct SkuCase {
        const char *sku;
        const char *bar;
        uint16_t    did;
        uint64_t    vram_bytes;
        uint64_t    bar0_bytes;
        bool        small_bar;
        uint32_t    smu_if_ver;
    } SkuCase;

    static const SkuCase kCases[] = {
        { "navi44-fullbar",      NULL,    RDNA4_PCI_DEV_NAVI44,     16ULL << 30, 16ULL << 30,  false, 0x31u },
        { "navi44-smallbar",     NULL,    RDNA4_PCI_DEV_NAVI44,     16ULL << 30, 256ULL << 20, true,  0x31u },
        { "navi48-fullbar",      NULL,    RDNA4_PCI_DEV_NAVI48_XT,  16ULL << 30, 16ULL << 30,  false, 0x34u },
        { "navi48-smallbar",     NULL,    RDNA4_PCI_DEV_NAVI48_XT,  16ULL << 30, 256ULL << 20, true,  0x34u },
        { "navi48-pro-fullbar",  NULL,    RDNA4_PCI_DEV_NAVI48_PRO, 32ULL << 30, 32ULL << 30,  false, 0x34u },
        { "navi48-pro-smallbar", NULL,    RDNA4_PCI_DEV_NAVI48_PRO, 32ULL << 30, 256ULL << 20, true,  0x34u },
        { "navi44",              "small", RDNA4_PCI_DEV_NAVI44,     16ULL << 30, 256ULL << 20, true,  0x31u },
        { "navi48",              "full",  RDNA4_PCI_DEV_NAVI48_XT,  16ULL << 30, 16ULL << 30,  false, 0x34u },
    };

    for (size_t i = 0u; i < sizeof(kCases) / sizeof(kCases[0]); ++i) {
        const SkuCase *c = &kCases[i];
        QemuTestRig rig;
        rig_setup(&rig, c->sku, c->bar, true, true);
        PCIDeviceClass *gk = &rig.gpu_cls.pci_class;

        /* PCI Vendor/Device ID and capability chain */
        const uint32_t id = gk->config_read(rig.gpu, PCI_VENDOR_ID, 4);
        CHECK((id & 0xFFFFu) == RDNA4_PCI_VENDOR_AMD);
        CHECK(((id >> 16) & 0xFFFFu) == c->did);

        const uint32_t cap0 = gk->config_read(rig.gpu, PCI_CAPABILITY_LIST, 1);
        CHECK(cap0 == RDNA4_PCI_CAP_PM_OFF);
        CHECK(gk->config_read(rig.gpu, RDNA4_PCI_CAP_PM_OFF, 1) == 0x01u);
        CHECK(gk->config_read(rig.gpu, RDNA4_PCI_CAP_PM_OFF + 1u, 1) == RDNA4_PCI_CAP_MSI_OFF);
        CHECK(gk->config_read(rig.gpu, RDNA4_PCI_CAP_MSI_OFF, 1) == 0x05u);
        CHECK(gk->config_read(rig.gpu, RDNA4_PCI_CAP_MSI_OFF + 1u, 1) == RDNA4_PCI_CAP_PCIE_OFF);
        CHECK(gk->config_read(rig.gpu, RDNA4_PCI_CAP_PCIE_OFF, 1) == 0x10u);
        CHECK((gk->config_read(rig.gpu, RDNA4_PCI_ECAP_REBAR_OFF, 4) & 0xFFFFu) == 0x0015u);

        /* PCIe BAR0, BAR2, BAR5, and Expansion ROM sizing probes */
        CHECK(probe_bar_size_64(gk, rig.gpu, 0x10u) == c->bar0_bytes);
        CHECK(probe_bar_size_64(gk, rig.gpu, 0x18u) == RDNA4_BAR2_DOORBELL_BYTES);
        CHECK(probe_bar_size_32(gk, rig.gpu, 0x24u, 0xFFFFFFF0u) == RDNA4_BAR5_MMIO_BYTES);
        CHECK(probe_bar_size_32(gk, rig.gpu, PCI_ROM_ADDRESS, 0xFFFFF800u) == RDNA4_VBIOS_ROM_SIZE);

        /* Expansion ROM contents: 0xAA55, matching PCIR DID, valid 8-bit checksum */
        MemoryRegion *rom_mr = rig.gpu->bars[PCI_ROM_SLOT];
        CHECK(rom_mr && rom_mr->size == RDNA4_VBIOS_ROM_SIZE);
        uint8_t rom_copy[RDNA4_VBIOS_ROM_SIZE];
        for (size_t off = 0u; off < RDNA4_VBIOS_ROM_SIZE; off += 4u) {
            const uint32_t w = (uint32_t)rom_mr->ops->read(rom_mr->opaque, off, 4u);
            wr_le32_buf(rom_copy, off, w);
        }
        CHECK(rom_copy[0] == 0x55u && rom_copy[1] == 0xAAu);
        CHECK(rdna4_pci_rom_checksum_ok(rom_copy, sizeof(rom_copy)));
        const uint16_t pcir_did = (uint16_t)(rom_copy[0xA6u] | ((uint16_t)rom_copy[0xA7u] << 8));
        CHECK(pcir_did == c->did);

        /* BAR5 RCC_CONFIG_MEMSIZE & SMU DriverIfVersion */
        CHECK((uint64_t)bar5_read32(&rig, RDNA4_REG_RCC_CONFIG_MEMSIZE) == (c->vram_bytes >> 20));
        bar5_write32(&rig, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_90, 0u);
        bar5_write32(&rig, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_82, 0u);
        bar5_write32(&rig, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_66, RDNA4_PPSMC_GET_DRIVER_IF_VERSION);
        CHECK(bar5_read32(&rig, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_90) == RDNA4_SMU_RESP_OK);
        CHECK(bar5_read32(&rig, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_82) == c->smu_if_ver);

        /* Small-BAR boundary + indirect MM_INDEX + ReBAR live resize */
        MemoryRegion *bar0 = rig.gpu->bars[0];
        const uint64_t high_off = (12ULL << 30) + 0x4000ULL;
        const uint32_t pat = 0x55AA0000u | (uint32_t)i;
        if (c->small_bar) {
            /* Direct BAR0 read beyond 256 MiB fails closed with 0xFFFFFFFF */
            bar0->ops->write(bar0->opaque, high_off, pat, 4u);
            CHECK(bar0->ops->read(bar0->opaque, high_off, 4u) == 0xFFFFFFFFu);
            /* Indirect BAR5 MM_INDEX/MM_DATA reaches top of VRAM cleanly */
            bar5_write32(&rig, RDNA4_REG_MM_INDEX, (uint32_t)(high_off & 0x7FFFFFFCu) | 0x80000000u);
            bar5_write32(&rig, RDNA4_REG_MM_INDEX_HI, (uint32_t)(high_off >> 31));
            bar5_write32(&rig, RDNA4_REG_MM_DATA, pat);
            CHECK(bar5_read32(&rig, RDNA4_REG_MM_DATA) == pat);
            /* ReBAR resize to 16 GiB via PCIe ECAP 0x200+8 updates BAR0 MemoryRegion live */
            gk->config_write(rig.gpu, RDNA4_PCI_ECAP_REBAR_OFF + 8u, (1u << 5) | (14u << 8), 4);
            CHECK(bar0->size == (16ULL << 30));
            CHECK(probe_bar_size_64(gk, rig.gpu, 0x10u) == (16ULL << 30));
            CHECK(bar0->ops->read(bar0->opaque, high_off, 4u) == pat);
        } else {
            bar0->ops->write(bar0->opaque, high_off, pat, 4u);
            CHECK(bar0->ops->read(bar0->opaque, high_off, 4u) == pat);
        }

        rig_teardown(&rig);
    }

    /* Fail-closed checks: unknown SKU, unknown bar, conflicting sku+bar */
    const char *bad_skus[3] = { "navi99-fullbar", "navi44-fullbar", "navi48" };
    const char *bad_bars[3] = { NULL,             "small",          "huge"   };
    for (int j = 0; j < 3; ++j) {
        QemuTestRig rig;
        rig_init_classes(&rig);
        rig.gpu = garnet_rdna4_mock_alloc();
        garnet_rdna4_mock_set_props(rig.gpu, bad_skus[j], bad_bars[j], true, true, 0xDEADBEEFu, false);
        Error *err = NULL;
        rig.gpu_cls.pci_class.realize(rig.gpu, &err);
        CHECK(err != NULL);
        CHECK(strlen(error_get_pretty(err)) > 0u);
        error_free(err);
        garnet_qemu_mock_free(rig.gpu);
    }
}

/* ---- Test 2: BAR0/BAR2/BAR5 MMIO & MES Doorbell + Fence + MSI ---- */
static void test_bar0_bar2_bar5_mes_doorbell(void) {
    QemuTestRig rig;
    rig_setup(&rig, "navi48-fullbar", NULL, false, false);
    rdna4_emu_device_t *emu = garnet_rdna4_mock_get_emu(rig.gpu);
    MemoryRegion *bar0 = rig.gpu->bars[0];
    MemoryRegion *bar2 = rig.gpu->bars[2];

    /* BAR0 1/2/4/8-byte access */
    bar0->ops->write(bar0->opaque, 0x2000u, 0x1122334455667788ULL, 8u);
    CHECK(bar0->ops->read(bar0->opaque, 0x2000u, 8u) == 0x1122334455667788ULL);
    CHECK(bar0->ops->read(bar0->opaque, 0x2000u, 4u) == 0x55667788u);
    CHECK(bar0->ops->read(bar0->opaque, 0x2004u, 2u) == 0x3344u);
    CHECK(bar0->ops->read(bar0->opaque, 0x2007u, 1u) == 0x11u);

    /* BAR5 scratchpad + SMU TestMessage */
    bar5_write32(&rig, RDNA4_REG_DRIVER_SCRATCH_0, 0xBEEF1234u);
    CHECK(bar5_read32(&rig, RDNA4_REG_DRIVER_SCRATCH_0) == 0xBEEF1234u);

    /* BAR2 doorbell executing MES SET_HW_RSRC + GFX queue RELEASE_MEM fence */
    const uint64_t mes_ring_off  = 0x01000000ULL;
    const uint64_t mes_fence_off = 0x01010000ULL;
    CHECK(rdna4_mes_configure_sched_ring(&emu->mes, 0x0000u,
                                         RDNA4_VRAM_MC_BASE + mes_ring_off, 256u));

    uint8_t mes_pkt[256];
    memset(mes_pkt, 0, sizeof(mes_pkt));
    wr_le32_buf(mes_pkt, 0u, 1u | (RDNA4_MES_OP_SET_HW_RSRC << 4) | (64u << 12));
    wr_le64_buf(mes_pkt, 200u, RDNA4_VRAM_MC_BASE + mes_fence_off);
    wr_le64_buf(mes_pkt, 208u, 0xABCDEF0123456789ULL);
    CHECK(rdna4_vram_write(&emu->pci, mes_ring_off, mes_pkt, sizeof(mes_pkt)));

    const uint32_t msi_before = rig.gpu->msi_count;
    bar2->ops->write(bar2->opaque, 0x0000u, 64u, 8u);
    CHECK(bar0->ops->read(bar0->opaque, mes_fence_off, 8u) == 0xABCDEF0123456789ULL);
    CHECK(emu->mes.hw_rsrc_configured);
    CHECK(rig.gpu->msi_count > msi_before);
    CHECK(emu->traps.total_recorded == 0u);

    rig_teardown(&rig);
}

/* ---- Test 3: Companion Func 1 GarnetHDAU (1002:ab40) & Two-Domain Isolation ---- */
static void test_hdau_companion_and_domain_isolation(void) {
    /* 1. Orphan garnet-hdau without Function 0 garnet-rdna4 MUST fail closed */
    {
        QemuTestRig orphan;
        rig_init_classes(&orphan);
        orphan.hda = garnet_hdau_mock_alloc();
        Error *err = NULL;
        orphan.hda_cls.pci_class.realize(orphan.hda, &err);
        CHECK(err != NULL);
        error_free(err);
        garnet_qemu_mock_free(orphan.hda);
    }

    /* 2. Paired Func 0 GPU + Func 1 GarnetHDAU with independent IOMMU domains */
    QemuTestRig rig;
    rig_setup(&rig, "navi48-fullbar", NULL, true, false);
    rdna4_emu_device_t *emu = garnet_rdna4_mock_get_emu(rig.gpu);
    PCIDeviceClass *hk = &rig.hda_cls.pci_class;
    MemoryRegion *hda_bar0 = rig.hda->bars[0];

    CHECK(garnet_rdna4_mock_get_hdau_peer(rig.gpu) == rig.hda);
    CHECK(hk->config_read(rig.hda, PCI_VENDOR_ID, 4) == 0xAB401002u);
    CHECK(probe_bar_size_32(hk, rig.hda, 0x10u, 0xFFFFFFF0u) == 16384u);
    /* Verify HDAU cap chain: 0x34 -> 0x60 (MSI) -> 0x50 (PM) -> 0x00 */
    CHECK(hk->config_read(rig.hda, PCI_CAPABILITY_LIST, 1) == 0x60u);
    CHECK(hk->config_read(rig.hda, 0x60u, 1) == 0x05u);
    CHECK(hk->config_read(rig.hda, 0x61u, 1) == RDNA4_HDA_PM_CAP_OFF);
    CHECK(hk->config_read(rig.hda, RDNA4_HDA_PM_CAP_OFF, 1) == 0x01u);

    /* HDA controller bring-up */
    CHECK(hda_bar0->ops->read(hda_bar0->opaque, RDNA4_HDA_REG_GCAP, 2u) == 0x4401u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_GCTL, 1u, 4u);
    CHECK((hda_bar0->ops->read(hda_bar0->opaque, RDNA4_HDA_REG_STATESTS, 2u) & 1u) != 0u);

    /* Map CORB/RIRB/BDL/PCM strictly in Domain 1 (HDAU), and GPU-only page in Domain 0 */
    uint8_t corb[1024], rirb[2048], bdl[64], pcm[4096], gpu_secret[4096];
    memset(corb, 0, sizeof(corb));
    memset(rirb, 0, sizeof(rirb));
    memset(bdl, 0, sizeof(bdl));
    memset(pcm, 0x3Cu, sizeof(pcm));
    memset(gpu_secret, 0x99u, sizeof(gpu_secret));

    const uint64_t corb_iova       = 0x0000000500000000ULL;
    const uint64_t rirb_iova       = 0x0000000500001000ULL;
    const uint64_t bdl_iova        = 0x0000000500002000ULL;
    const uint64_t pcm_iova        = 0x0000000500003000ULL;
    const uint64_t gpu_secret_iova = 0x0000000600000000ULL;

    /* Verb slot 1: codec 0 GET_PARAMETER vendor ID (0xF00, param 0) */
    wr_le32_buf(corb, 4u, (0xF00u << 8) | 0x00u);
    wr_le64_buf(bdl, 0u, pcm_iova);
    wr_le32_buf(bdl, 8u, sizeof(pcm));
    wr_le32_buf(bdl, 12u, 1u);

    CHECK(qemu_mock_iommu_map(&rig.iommu, RDNA4_IOMMU_DOMAIN_HDAU, corb_iova, corb, sizeof(corb), true, false));
    CHECK(qemu_mock_iommu_map(&rig.iommu, RDNA4_IOMMU_DOMAIN_HDAU, rirb_iova, rirb, sizeof(rirb), true, true));
    CHECK(qemu_mock_iommu_map(&rig.iommu, RDNA4_IOMMU_DOMAIN_HDAU, bdl_iova, bdl, sizeof(bdl), true, false));
    CHECK(qemu_mock_iommu_map(&rig.iommu, RDNA4_IOMMU_DOMAIN_HDAU, pcm_iova, pcm, sizeof(pcm), true, false));
    CHECK(qemu_mock_iommu_map(&rig.iommu, RDNA4_IOMMU_DOMAIN_GPU, gpu_secret_iova, gpu_secret, sizeof(gpu_secret), true, true));

    /* CORB/RIRB verb execution through Domain 1 */
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_CORBLBASE, (uint32_t)corb_iova, 4u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_CORBUBASE, (uint32_t)(corb_iova >> 32), 4u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_RIRBLBASE, (uint32_t)rirb_iova, 4u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_RIRBUBASE, (uint32_t)(rirb_iova >> 32), 4u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_CORBCTL, 0x02u, 1u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_CORBWP, 1u, 2u);
    const uint32_t codec_vid = (uint32_t)rirb[8] | ((uint32_t)rirb[9] << 8) |
                               ((uint32_t)rirb[10] << 16) | ((uint32_t)rirb[11] << 24);
    CHECK(codec_vid == 0x1002AA01u);

    /* SD0 stream DMA advances in Domain 1 and notifies Function 1 MSI only */
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_SD0_BDPL, (uint32_t)bdl_iova, 4u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_SD0_BDPU, (uint32_t)(bdl_iova >> 32), 4u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_SD0_CBL, 196608u, 4u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_SD0_CTL, 0x00100002u, 4u);
    CHECK(rdna4_hdau_step_dma(&emu->vcn_hdau, 24576u));
    CHECK(hda_bar0->ops->read(hda_bar0->opaque, RDNA4_HDA_REG_SD0_LPIB, 4u) == 24576u);
    CHECK(rig.hda->msi_count == 1u && rig.gpu->msi_count == 0u);
    CHECK(emu->traps.total_recorded == 0u);

    /* Cross-domain trap A: Func 1 (Domain 1) reading Func 0's Domain 0 IOVA MUST fail closed */
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_SD0_BDPL, (uint32_t)gpu_secret_iova, 4u);
    hda_bar0->ops->write(hda_bar0->opaque, RDNA4_HDA_REG_SD0_BDPU, (uint32_t)(gpu_secret_iova >> 32), 4u);
    CHECK(!rdna4_hdau_step_dma(&emu->vcn_hdau, 24576u));
    CHECK(rdna4_trap_count_code(&emu->traps, RDNA4_TRAP_IOMMU_CROSS_DOMAIN) == 1u);
    const GarnetDmarDiag *diag = garnet_rdna4_mock_get_dmar_diag(rig.gpu);
    CHECK(diag->last_reason == GARNET_DMAR_FAULT_CROSS_DOMAIN);
    CHECK(diag->last_domain == RDNA4_IOMMU_DOMAIN_HDAU);
    CHECK(diag->last_owner_domain == RDNA4_IOMMU_DOMAIN_GPU);
    CHECK(diag->last_iova == gpu_secret_iova);

    /* Cross-domain trap B: Func 0 (Domain 0) VMID 15 reading Func 1's Domain 1 IOVA MUST fail closed */
    const uint64_t va_cross = 0x0000123400001000ULL;
    const uint64_t pte_cross = pcm_iova | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM | RDNA4_PTE_READABLE;
    setup_vmid15_4level_pt(emu, va_cross, pte_cross);
    uint32_t stolen = 0x12345678u;
    CHECK(!rdna4_gmc_vm_read(&emu->gmc, 15u, va_cross, &stolen, sizeof(stolen), "test/gpu-cross"));
    CHECK(stolen == 0xFFFFFFFFu); /* Poisoned on DMAR read failure */
    CHECK(rdna4_trap_count_code(&emu->traps, RDNA4_TRAP_IOMMU_CROSS_DOMAIN) == 2u);
    CHECK(diag->last_domain == RDNA4_IOMMU_DOMAIN_GPU);
    CHECK(diag->last_owner_domain == RDNA4_IOMMU_DOMAIN_HDAU);

    /* Verify clean Func 1 teardown unlinks peer pointer on Func 0 */
    rig.hda_cls.pci_class.exit(rig.hda);
    rig.hda_realized = false;
    CHECK(garnet_rdna4_mock_get_hdau_peer(rig.gpu) == NULL);

    rig_teardown(&rig);
}

/* ---- Test 4: intel-iommu DMAR Map/Unmap/UAF Traps, Bus Master Gate & QOM Fault Injection ---- */
static void test_dmar_traps_uaf_and_fault_injection(void) {
    QemuTestRig rig;
    rig_setup(&rig, "navi44-fullbar", NULL, false, false);
    rdna4_emu_device_t *emu = garnet_rdna4_mock_get_emu(rig.gpu);
    const GarnetDmarDiag *diag = garnet_rdna4_mock_get_dmar_diag(rig.gpu);

    uint8_t rw_page[4096], ro_page[4096];
    memset(rw_page, 0x5Au, sizeof(rw_page));
    memset(ro_page, 0x33u, sizeof(ro_page));
    const uint64_t rw_iova = 0x0000000100000000ULL;
    const uint64_t ro_iova = 0x0000000200000000ULL;
    const uint64_t unmapped_iova = 0x0000000900000000ULL;

    CHECK(qemu_mock_iommu_map(&rig.iommu, RDNA4_IOMMU_DOMAIN_GPU, rw_iova, rw_page, sizeof(rw_page), true, true));
    CHECK(qemu_mock_iommu_map(&rig.iommu, RDNA4_IOMMU_DOMAIN_GPU, ro_iova, ro_page, sizeof(ro_page), true, false));

    const uint64_t va_rw = 0x0000100000001000ULL;
    const uint64_t pte_rw = rw_iova | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM |
                            RDNA4_PTE_READABLE | RDNA4_PTE_WRITEABLE;
    setup_vmid15_4level_pt(emu, va_rw, pte_rw);

    /* 1. Valid mapped DMA read and write via VMID 15 -> GMC -> QEMU -> intel-iommu */
    uint32_t v = 0u;
    CHECK(rdna4_gmc_vm_read(&emu->gmc, 15u, va_rw, &v, sizeof(v), "test/dmar-rw"));
    CHECK(v == 0x5A5A5A5Au);
    const uint32_t wv = 0xC0FFEE42u;
    CHECK(rdna4_gmc_vm_write(&emu->gmc, 15u, va_rw + 16u, &wv, sizeof(wv), "test/dmar-rw"));
    CHECK(rdna4_gmc_vm_read(&emu->gmc, 15u, va_rw + 16u, &v, sizeof(v), "test/dmar-rw"));
    CHECK(v == wv);
    CHECK(diag->dma_reads == 2u && diag->dma_writes == 1u && diag->fault_count == 0u);

    /* 2. Unmapped IOVA traps fail-closed and poisons read buffer */
    v = 0x11223344u;
    CHECK(!rdna4_iommu_dma_read(&emu->gmc, RDNA4_IOMMU_DOMAIN_GPU, unmapped_iova, &v, 4u, "test/unmapped"));
    CHECK(v == 0xFFFFFFFFu);
    CHECK(diag->last_reason == GARNET_DMAR_FAULT_UNMAPPED);
    CHECK(diag->last_iova == unmapped_iova);
    CHECK(rdna4_trap_count_code(&emu->traps, RDNA4_TRAP_IOMMU_UNMAPPED) == 1u);

    /* 3. Write to Read-Only mapping traps PERM fail-closed */
    CHECK(!rdna4_iommu_dma_write(&emu->gmc, RDNA4_IOMMU_DOMAIN_GPU, ro_iova, &wv, 4u, "test/ro-write"));
    CHECK(diag->last_reason == GARNET_DMAR_FAULT_PERM);
    CHECK(rdna4_trap_count_code(&emu->traps, RDNA4_TRAP_IOMMU_PERM) == 1u);
    CHECK(ro_page[0] == 0x33u);

    /* 4. PCI_COMMAND_MASTER disabled traps BUS_MASTER_OFF even for valid mapped IOVA */
    rig.gpu_cls.pci_class.config_write(rig.gpu, PCI_COMMAND, PCI_COMMAND_IO | PCI_COMMAND_MEMORY, 2);
    CHECK(!rdna4_gmc_vm_read(&emu->gmc, 15u, va_rw, &v, sizeof(v), "test/bme-off"));
    CHECK(diag->last_reason == GARNET_DMAR_FAULT_BUS_MASTER_OFF);
    rig.gpu_cls.pci_class.config_write(rig.gpu, PCI_COMMAND,
                                       PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER, 2);
    CHECK(rdna4_gmc_vm_read(&emu->gmc, 15u, va_rw, &v, sizeof(v), "test/bme-on"));
    CHECK(v == 0x5A5A5A5Au);

    /* 5. Live QOM DMAR fault injection (single-shot read-only rule on rw_iova) */
    Error *err = NULL;
    CHECK(object_property_set_str(
        OBJECT(rig.gpu), "dmar-fault",
        "domain=0,iova=0x100000000,size=0x1000,dir=r,count=1,kind=unmapped", &err));
    CHECK(err == NULL);

    /* Write should bypass read-only rule */
    const uint32_t wv2 = 0x44556677u;
    CHECK(rdna4_gmc_vm_write(&emu->gmc, 15u, va_rw + 32u, &wv2, sizeof(wv2), "test/inject-w-bypass"));
    CHECK(diag->injected_hits == 0u);

    /* First read hits single-shot fault injector */
    v = 0u;
    CHECK(!rdna4_gmc_vm_read(&emu->gmc, 15u, va_rw + 32u, &v, sizeof(v), "test/inject-r-hit"));
    CHECK(v == 0xFFFFFFFFu);
    CHECK(diag->injected_hits == 1u);
    CHECK(diag->last_reason == GARNET_DMAR_FAULT_INJECTED);

    /* Second read succeeds once single-shot count expired */
    CHECK(rdna4_gmc_vm_read(&emu->gmc, 15u, va_rw + 32u, &v, sizeof(v), "test/inject-r-after"));
    CHECK(v == wv2);

    /* Check QOM dmar-status diagnostic getter & malformed dmar-fault rejection */
    char *status = object_property_get_str(OBJECT(rig.gpu), "dmar-status", &err);
    CHECK(status != NULL && err == NULL);
    CHECK(strstr(status, "injected=1") != NULL);
    CHECK(strstr(status, "last_reason=injected") != NULL);
    g_free(status);

    CHECK(!object_property_set_str(OBJECT(rig.gpu), "dmar-fault", "bogus=123", &err));
    CHECK(err != NULL);
    error_free(err);
    err = NULL;

    /* 6. Post-unmap UAF trap: unmap rw_iova, re-issue VMID 15 DMA -> MUST trap UAF! */
    CHECK(qemu_mock_iommu_unmap(&rig.iommu, RDNA4_IOMMU_DOMAIN_GPU, rw_iova));
    v = 0x12345678u;
    CHECK(!rdna4_gmc_vm_read(&emu->gmc, 15u, va_rw, &v, sizeof(v), "test/uaf-read"));
    CHECK(v == 0xFFFFFFFFu);
    CHECK(diag->last_reason == GARNET_DMAR_FAULT_UAF);
    CHECK(diag->last_iova == rw_iova);
    CHECK(rdna4_trap_count_code(&emu->traps, RDNA4_TRAP_IOMMU_UAF) == 1u);

    rig_teardown(&rig);
}

/* ---- Test 5: S3 D3cold -> D0 (QOM + PCI PMCSR) & VRAM Loss Simulation ---- */
static void test_s3_d3cold_pmcsr_and_vram_loss(void) {
    QemuTestRig rig;
    rig_setup(&rig, "navi48-fullbar", NULL, true, true);
    rdna4_emu_device_t *emu = garnet_rdna4_mock_get_emu(rig.gpu);
    PCIDeviceClass *gk = &rig.gpu_cls.pci_class;
    PCIDeviceClass *hk = &rig.hda_cls.pci_class;
    MemoryRegion *bar0 = rig.gpu->bars[0];

    uint8_t dma_page[4096];
    memset(dma_page, 0x77u, sizeof(dma_page));
    const uint64_t dma_iova = 0x0000000300000000ULL;
    CHECK(qemu_mock_iommu_map(&rig.iommu, RDNA4_IOMMU_DOMAIN_GPU, dma_iova, dma_page, sizeof(dma_page), true, true));

    /* Write VRAM sentinel, scratchpad, and power up DCN DOMAIN1 */
    bar0->ops->write(bar0->opaque, 0x00500000ULL, 0x13572468u, 4u);
    bar5_write32(&rig, RDNA4_REG_DRIVER_SCRATCH_0, 0xCAFE1111u);
    bar5_write32(&rig, RDNA4_DMU_SEG2_BASE + 0x0082u, 1u);
    CHECK((bar5_read32(&rig, RDNA4_DMU_SEG2_BASE + 0x0083u) & 0xC0000000u) == 0u);

    /* Cycle 1: Explicit QOM S3 D3cold -> D0 with custom poison 0xBAD0C0DE */
    Error *err = NULL;
    CHECK(object_property_set_str(OBJECT(rig.gpu), "s3-state", "d3cold:0xBAD0C0DE", &err));
    CHECK(err == NULL);
    CHECK(gk->config_read(rig.gpu, PCI_VENDOR_ID, 4) == 0xFFFFFFFFu);
    CHECK(hk->config_read(rig.hda, PCI_VENDOR_ID, 4) == 0xFFFFFFFFu);
    CHECK(bar0->ops->read(bar0->opaque, 0x00500000ULL, 4u) == 0xFFFFFFFFu);
    CHECK(bar5_read32(&rig, RDNA4_REG_RCC_CONFIG_MEMSIZE) == 0xFFFFFFFFu);

    uint32_t tmp = 0u;
    CHECK(!rdna4_iommu_dma_read(&emu->gmc, RDNA4_IOMMU_DOMAIN_GPU, dma_iova, &tmp, 4u, "test/s3-dma"));
    CHECK(garnet_rdna4_mock_get_dmar_diag(rig.gpu)->last_reason == GARNET_DMAR_FAULT_POWER_STATE_D3);

    CHECK(object_property_set_str(OBJECT(rig.gpu), "s3-state", "d0", &err));
    CHECK(err == NULL);
    CHECK(emu->s3_cycle_count == 1u);
    CHECK(gk->config_read(rig.gpu, PCI_VENDOR_ID, 4) == 0x75501002u);
    CHECK(hk->config_read(rig.hda, PCI_VENDOR_ID, 4) == 0xAB401002u);
    CHECK(bar5_read32(&rig, RDNA4_REG_DRIVER_SCRATCH_0) == 0u);
    CHECK((bar5_read32(&rig, RDNA4_DMU_SEG2_BASE + 0x0083u) & 0xC0000000u) == 0x80000000u);
    CHECK(bar0->ops->read(bar0->opaque, 0x00500000ULL, 4u) == 0xBAD0C0DEu);

    /* Cold re-init writes fresh VRAM cleanly */
    bar0->ops->write(bar0->opaque, 0x00500000ULL, 0x2026CAFEu, 4u);
    CHECK(bar0->ops->read(bar0->opaque, 0x00500000ULL, 4u) == 0x2026CAFEu);

    /* Cycle 2: PCI PMCSR D0 -> D3hot -> D0 reset & default 0xDEADBEEF VRAM poison */
    gk->config_write(rig.gpu, RDNA4_PCI_CAP_PM_OFF + 4u, 0x0003u, 2);
    CHECK((gk->config_read(rig.gpu, RDNA4_PCI_CAP_PM_OFF + 4u, 2) & 0x3u) == 3u);
    CHECK(!rdna4_iommu_dma_read(&emu->gmc, RDNA4_IOMMU_DOMAIN_GPU, dma_iova, &tmp, 4u, "test/d3hot-dma"));
    CHECK(garnet_rdna4_mock_get_dmar_diag(rig.gpu)->last_reason == GARNET_DMAR_FAULT_POWER_STATE_D3);

    gk->config_write(rig.gpu, RDNA4_PCI_CAP_PM_OFF + 4u, 0x0000u, 2);
    CHECK(emu->s3_cycle_count == 2u);
    CHECK((gk->config_read(rig.gpu, RDNA4_PCI_CAP_PM_OFF + 4u, 2) & 0x3u) == 0u);
    CHECK(bar0->ops->read(bar0->opaque, 0x00500000ULL, 4u) == 0xDEADBEEFu);
    CHECK(rdna4_iommu_dma_read(&emu->gmc, RDNA4_IOMMU_DOMAIN_GPU, dma_iova, &tmp, 4u, "test/d0-dma"));
    CHECK(tmp == 0x77777777u);

    char *s3_str = object_property_get_str(OBJECT(rig.gpu), "s3-state", &err);
    CHECK(s3_str != NULL && err == NULL);
    CHECK(strstr(s3_str, "state=d0,cycles=2") != NULL);
    g_free(s3_str);

    rig_teardown(&rig);
}

/* ---- Test 6: Live QOM HPD Hotplug Trigger & Error Handling ---- */
static void test_live_hpd_hotplug_qom(void) {
    QemuTestRig rig;
    rig_setup(&rig, "navi48-fullbar", NULL, false, true);
    rdna4_emu_device_t *emu = garnet_rdna4_mock_get_emu(rig.gpu);

    Error *err = NULL;
    char *initial = object_property_get_str(OBJECT(rig.gpu), "hpd-event", &err);
    CHECK(initial != NULL && err == NULL);
    CHECK(strcmp(initial, "p0=1,p1=1,p2=1,p3=1") == 0);
    g_free(initial);

    /* Unplug port 0 -> sense drops, INT_STATUS latches, MSI fires */
    const uint32_t msi0 = rig.gpu->msi_count;
    CHECK(object_property_set_str(OBJECT(rig.gpu), "hpd-event", "port=0,connected=0", &err));
    CHECK(err == NULL);
    CHECK(!emu->dcn.ports[0].connected);
    CHECK(emu->dcn.ports[0].hpd_int_status == 0x00000001u);
    CHECK(rig.gpu->msi_count == msi0 + 1u);

    /* Reconnect port 0 -> sense returns, long HPD latches, MSI fires */
    CHECK(object_property_set_str(OBJECT(rig.gpu), "hpd-event", "port=0,connected=1", &err));
    CHECK(err == NULL);
    CHECK(emu->dcn.ports[0].connected);
    CHECK(emu->dcn.ports[0].hpd_int_status == 0x00000013u);
    CHECK(rig.gpu->msi_count == msi0 + 2u);

    /* Short HPD IRQ on port 0 -> RX_INT_STATUS[8] latches */
    CHECK(object_property_set_str(OBJECT(rig.gpu), "hpd-event", "port=0,connected=1,short=1", &err));
    CHECK(err == NULL);
    CHECK(emu->dcn.ports[0].hpd_int_status == 0x00000112u);
    CHECK(rig.gpu->msi_count == msi0 + 3u);

    /* Out-of-range port and malformed syntax fail closed */
    CHECK(!object_property_set_str(OBJECT(rig.gpu), "hpd-event", "port=9,connected=1", &err));
    CHECK(err != NULL);
    error_free(err);
    err = NULL;

    CHECK(!object_property_set_str(OBJECT(rig.gpu), "hpd-event", "port=0", &err));
    CHECK(err != NULL);
    error_free(err);

    rig_teardown(&rig);
}

/* ---- Test 7: Existing Selftest Entry Point Regression ---- */
static void test_builtin_selftest(void) {
    CHECK(garnet_qemu_mock_selftest() == 0);
}

int main(void) {
    printf("Garnet QEMU PCIe Device & intel-iommu DMAR Smoke Suite\n");
    RUN_TEST(test_all_sku_profiles_bars_and_rom);
    RUN_TEST(test_bar0_bar2_bar5_mes_doorbell);
    RUN_TEST(test_hdau_companion_and_domain_isolation);
    RUN_TEST(test_dmar_traps_uaf_and_fault_injection);
    RUN_TEST(test_s3_d3cold_pmcsr_and_vram_loss);
    RUN_TEST(test_live_hpd_hotplug_qom);
    RUN_TEST(test_builtin_selftest);
    printf("ALL %u/%u QEMU DEVICE TESTS PASSED.\n", g_tests_passed, g_tests_run);
    return 0;
}
