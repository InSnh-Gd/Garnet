/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_emu_core.c: Core hardware test suite validating all Navi 44/48 Full/Small-BAR
 * SKU profiles, synthetic VBIOS ROMs, PSP/SMU (FAMS2, GFXOFF, OverDrive bounds),
 * GMC 12.0 + MMHUB VMID 15 4-level page walk + PTE.DCC + strict IOMMU/DMAR traps,
 * MES 12.1 UMQ/KCQ/GFX doorbells + hang injection + isolated single-queue reset,
 * VCN 5.0 + GarnetHDAU Func 1 independent IOMMU domain, S3 D3cold->D0 VRAM loss
 * recovery, pure-C AUX/DPCD transport, and the QEMU plugin wrapper selftest.
 */
#include "rdna4_emu_device.h"

#include "dcn41_hdmi_frl.h"
#include "dp_aux_transport.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int garnet_qemu_mock_selftest(void);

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

/* ---- Helpers ---- */
static void wr_le32_buf(uint8_t *p, size_t off, uint32_t v) {
    p[off]     = (uint8_t)(v & 0xFFu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
    p[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
    p[off + 3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_le64_buf(uint8_t *p, size_t off, uint64_t v) {
    wr_le32_buf(p, off, (uint32_t)(v & 0xFFFFFFFFu));
    wr_le32_buf(p, off + 4u, (uint32_t)(v >> 32));
}

static uint32_t smu_send(rdna4_emu_device_t *dev, uint32_t msg, uint32_t param, uint32_t *out_arg) {
    rdna4_emu_mmio_write32(dev, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_90, 0u);
    rdna4_emu_mmio_write32(dev, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_82, param);
    rdna4_emu_mmio_write32(dev, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_66, msg);
    const uint32_t resp = rdna4_emu_mmio_read32(dev, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_90);
    if (out_arg) {
        *out_arg = rdna4_emu_mmio_read32(dev, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_82);
    }
    return resp;
}

static uint32_t mm_index_read32(rdna4_emu_device_t *dev, uint64_t vram_off) {
    rdna4_emu_mmio_write32(dev, RDNA4_REG_MM_INDEX,
                           (uint32_t)(vram_off & 0x7FFFFFFCu) | 0x80000000u);
    rdna4_emu_mmio_write32(dev, RDNA4_REG_MM_INDEX_HI, (uint32_t)(vram_off >> 31));
    return rdna4_emu_mmio_read32(dev, RDNA4_REG_MM_DATA);
}

static void mm_index_write32(rdna4_emu_device_t *dev, uint64_t vram_off, uint32_t val) {
    rdna4_emu_mmio_write32(dev, RDNA4_REG_MM_INDEX,
                           (uint32_t)(vram_off & 0x7FFFFFFCu) | 0x80000000u);
    rdna4_emu_mmio_write32(dev, RDNA4_REG_MM_INDEX_HI, (uint32_t)(vram_off >> 31));
    rdna4_emu_mmio_write32(dev, RDNA4_REG_MM_DATA, val);
}

/* ---- Test 1: All 6 SKU Profiles (Navi 44 & Navi 48 Full/Small-BAR + VBIOS ROM) ---- */
static void test_sku_profiles_rebar_and_rom(void) {
    for (int s = 0; s < (int)RDNA4_SKU_COUNT; ++s) {
        rdna4_emu_device_t dev;
        CHECK(rdna4_emu_init(&dev, (rdna4_sku_id_t)s, NULL));

        const uint32_t id = rdna4_emu_pci_cfg_read(&dev, 0u, 0x00u, 4u);
        CHECK((id & 0xFFFFu) == RDNA4_PCI_VENDOR_AMD);
        CHECK(((id >> 16) & 0xFFFFu) == dev.sku->device_id);

        const uint32_t mem_mb = rdna4_emu_mmio_read32(&dev, RDNA4_REG_RCC_CONFIG_MEMSIZE);
        CHECK((uint64_t)mem_mb == (dev.sku->vram_total_bytes >> 20));

        /* Check synthetic VBIOS / AtomBIOS ROM */
        size_t rom_len = 0u;
        const uint8_t *rom = rdna4_pci_get_rom(&dev.pci, &rom_len);
        CHECK(rom != NULL && rom_len == RDNA4_VBIOS_ROM_SIZE);
        CHECK(rom[0] == 0x55u && rom[1] == 0xAAu);
        CHECK(rdna4_pci_rom_checksum_ok(rom, rom_len));
        /* Verify PCIR device ID matches SKU */
        const uint16_t pcir_did = (uint16_t)(rom[0xA6u] | ((uint16_t)rom[0xA7u] << 8));
        CHECK(pcir_did == dev.sku->device_id);

        /* Verify BAR0 aperture limits & MM_INDEX indirect access beyond Small-BAR */
        const uint64_t high_off = dev.sku->vram_total_bytes - 0x40000ULL;
        const uint32_t pat = 0xA55A0000u | (uint32_t)s;
        if (dev.sku->small_bar) {
            CHECK(dev.pci.bar0_active_size == (256ULL << 20));
            /* Direct BAR0 write beyond 256 MiB must fail */
            CHECK(!rdna4_emu_bar0_write(&dev, high_off, &pat, sizeof(pat)));
            /* Indirect MM_INDEX access reaches full 16/32 GiB VRAM cleanly */
            mm_index_write32(&dev, high_off, pat);
            CHECK(mm_index_read32(&dev, high_off) == pat);
            /* ReBAR resize to 16 GiB via PCIe ECAP 0x200+8 enables direct BAR0 */
            rdna4_emu_pci_cfg_write(&dev, 0u, RDNA4_PCI_ECAP_REBAR_OFF + 8u, 4u, (1u << 5) | (14u << 8));
            CHECK(dev.pci.bar0_active_size == (16ULL << 30));
            uint32_t rb = 0u;
            if (high_off < dev.pci.bar0_active_size) {
                CHECK(rdna4_emu_bar0_read(&dev, high_off, &rb, sizeof(rb)));
                CHECK(rb == pat);
            }
        } else {
            CHECK(dev.pci.bar0_active_size == dev.sku->vram_total_bytes);
            CHECK(rdna4_emu_bar0_write(&dev, high_off, &pat, sizeof(pat)));
            uint32_t rb = 0u;
            CHECK(rdna4_emu_bar0_read(&dev, high_off, &rb, sizeof(rb)));
            CHECK(rb == pat);
        }

        rdna4_emu_destroy(&dev);
    }
}

/* ---- Test 2: PSP Bring-up + SMU 14.0 (UCLK pin/unpin, FAMS2, GFXOFF, OverDrive bounds) ---- */
static void test_psp_smu_fams2_gfxoff_overdrive(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, NULL));

    /* 1. PSP IFWI ready + LoadSOSDrv + GPCOM ring SETUP_TMR + LOAD_IP_FW */
    CHECK((rdna4_emu_mmio_read32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_33) & 0x80000000u) != 0u);
    CHECK(rdna4_emu_mmio_read32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_81) == 0u);
    rdna4_emu_mmio_write32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_35, 0x20000u); /* LoadSOSDrv */
    CHECK(rdna4_emu_mmio_read32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_81) != 0u);

    const uint64_t ring_mc = RDNA4_VRAM_MC_BASE + 0x00100000ULL;
    const uint64_t cmd_mc  = RDNA4_VRAM_MC_BASE + 0x00104000ULL;
    const uint64_t fnc_mc  = RDNA4_VRAM_MC_BASE + 0x00108000ULL;
    rdna4_emu_mmio_write32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_101, (uint32_t)ring_mc);
    rdna4_emu_mmio_write32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_102, (uint32_t)(ring_mc >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_103, 4096u);
    rdna4_emu_mmio_write32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_64, 0x00020000u); /* INIT_GPCOM_RING */

    /* Submit SETUP_TMR (cmd_id=5) via GPCOM ring */
    uint8_t cmd[128];
    memset(cmd, 0, sizeof(cmd));
    wr_le32_buf(cmd, 8u, 5u);           /* SETUP_TMR */
    wr_le32_buf(cmd, 20u, 64u);         /* resp_offset */
    wr_le32_buf(cmd, 28u, 0x00200000u); /* TMR lo */
    wr_le32_buf(cmd, 36u, 4u * 1024u * 1024u);
    CHECK(rdna4_vram_write(&dev.pci, 0x00104000ULL, cmd, sizeof(cmd)));

    uint8_t frame[64];
    memset(frame, 0, sizeof(frame));
    wr_le64_buf(frame, 0u, cmd_mc);
    wr_le32_buf(frame, 8u, sizeof(cmd));
    wr_le64_buf(frame, 12u, fnc_mc);
    wr_le32_buf(frame, 20u, 0x11223344u);
    CHECK(rdna4_vram_write(&dev.pci, 0x00100000ULL, frame, sizeof(frame)));
    rdna4_emu_mmio_write32(&dev, RDNA4_MP0_BASE + RDNA4_MP0_C2PMSG_67, 1u);

    uint32_t fence_rb = 0u;
    CHECK(rdna4_vram_read(&dev.pci, 0x00108000ULL, &fence_rb, sizeof(fence_rb)));
    CHECK(fence_rb == 0x11223344u);
    CHECK(dev.psp_smu.psp.tmr_ready);

    /* 2. SMU 14.0 TestMessage, DriverIfVersion, Metrics table */
    uint32_t arg = 0u;
    CHECK(smu_send(&dev, RDNA4_PPSMC_TEST_MESSAGE, 0xABCD0001u, &arg) == RDNA4_SMU_RESP_OK);
    CHECK(arg == 0xABCD0002u);
    CHECK(smu_send(&dev, RDNA4_PPSMC_GET_DRIVER_IF_VERSION, 0u, &arg) == RDNA4_SMU_RESP_OK);
    CHECK(arg == 0x34u);

    const uint64_t dram_mc = RDNA4_VRAM_MC_BASE + 0x00E00000ULL;
    CHECK(smu_send(&dev, RDNA4_PPSMC_SET_DRIVER_DRAM_HI, (uint32_t)(dram_mc >> 32), NULL) == RDNA4_SMU_RESP_OK);
    CHECK(smu_send(&dev, RDNA4_PPSMC_SET_DRIVER_DRAM_LO, (uint32_t)dram_mc, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(smu_send(&dev, RDNA4_PPSMC_TRANSFER_SMU2DRAM, RDNA4_SMU_TABLE_METRICS, NULL) == RDNA4_SMU_RESP_OK);

    /* 3. UCLK Pin / Unpin + FAMS2 v2.1 state machine */
    CHECK(smu_send(&dev, RDNA4_PPSMC_SET_HARD_MIN_BY_FREQ, (RDNA4_PPCLK_UCLK << 16) | 1250u, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(dev.psp_smu.smu.uclk_pinned);
    CHECK(dev.psp_smu.smu.curr_clk_mhz[RDNA4_PPCLK_UCLK] == 1250u);
    CHECK(smu_send(&dev, RDNA4_PPSMC_SET_HARD_MIN_BY_FREQ, (RDNA4_PPCLK_UCLK << 16) | 96u, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(!dev.psp_smu.smu.uclk_pinned);
    CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, true, 0x1u));
    CHECK(rdna4_smu_fams2_is_active(&dev.psp_smu));
    CHECK(dev.psp_smu.smu.curr_clk_mhz[RDNA4_PPCLK_UCLK] == 96u);

    /* 4. GFXOFF entry/exit + GC MMIO trap when entered */
    CHECK(smu_send(&dev, RDNA4_PPSMC_ALLOW_GFXOFF, 0u, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(dev.psp_smu.smu.gfxoff_entered);
    const uint32_t bad_gc = rdna4_emu_mmio_read32(&dev, RDNA4_GC_SEG1_BASE + RDNA4_GC1_CP_MES_INSTR_PNTR);
    CHECK(bad_gc == 0xFFFFFFFFu);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_GFXOFF_MMIO) == 1u);
    CHECK(smu_send(&dev, RDNA4_PPSMC_DISALLOW_GFXOFF, 0u, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(rdna4_emu_mmio_read32(&dev, RDNA4_GC_SEG1_BASE + RDNA4_GC1_CP_MES_INSTR_PNTR) > 1u);

    /* 5. OverDrive 5-point fan curve & PPT power-cap bounds validation */
    CHECK(smu_send(&dev, RDNA4_PPSMC_TRANSFER_SMU2DRAM, RDNA4_SMU_TABLE_OVERDRIVE, NULL) == RDNA4_SMU_RESP_OK);
    uint8_t od[RDNA4_OD_TABLE_BYTES];
    CHECK(rdna4_vram_read(&dev.pci, 0x00E00000ULL, od, sizeof(od)));

    /* Valid custom 5-point fan curve + +8% PPT */
    od[36] = 8u; od[37] = 0u; /* Ppt = +8% (within [-30, +10]) */
    const uint8_t good_t[5] = { 35u, 48u, 62u, 76u, 90u };
    const uint8_t good_p[5] = { 25u, 38u, 55u, 75u, 98u };
    memcpy(od + 40u, good_p, 5u);
    memcpy(od + 46u, good_t, 5u);
    od[62] = 1u; /* Manual linear */
    CHECK(rdna4_vram_write(&dev.pci, 0x00E00000ULL, od, sizeof(od)));
    CHECK(smu_send(&dev, RDNA4_PPSMC_TRANSFER_DRAM2SMU, RDNA4_SMU_TABLE_OVERDRIVE, &arg) == RDNA4_SMU_RESP_OK);
    CHECK(arg == 0x00u && dev.psp_smu.smu.od.ppt_offset_pct == 8 && dev.psp_smu.smu.od.apply_count == 1u);

    /* Out-of-bounds PPT (+25% > +10% limit) MUST be rejected */
    od[36] = 25u; od[37] = 0u;
    CHECK(rdna4_vram_write(&dev.pci, 0x00E00000ULL, od, sizeof(od)));
    CHECK(smu_send(&dev, RDNA4_PPSMC_TRANSFER_DRAM2SMU, RDNA4_SMU_TABLE_OVERDRIVE, &arg) == RDNA4_SMU_RESP_FAILED);
    CHECK(arg == 0xFFu && dev.psp_smu.smu.od.reject_count == 1u);

    /* Non-monotonic fan curve temperature MUST be rejected */
    od[36] = 5u; od[37] = 0u;
    od[46 + 2] = 70u; od[46 + 3] = 65u; /* Decreasing temp! */
    CHECK(rdna4_vram_write(&dev.pci, 0x00E00000ULL, od, sizeof(od)));
    CHECK(smu_send(&dev, RDNA4_PPSMC_TRANSFER_DRAM2SMU, RDNA4_SMU_TABLE_OVERDRIVE, &arg) == RDNA4_SMU_RESP_FAILED);
    CHECK(dev.psp_smu.smu.od.reject_count == 2u);

    /* Non-monotonic fan curve PWM MUST be rejected */
    memcpy(od + 46u, good_t, 5u);
    od[40 + 2] = 60u; od[40 + 3] = 50u; /* Decreasing PWM! */
    CHECK(rdna4_vram_write(&dev.pci, 0x00E00000ULL, od, sizeof(od)));
    CHECK(smu_send(&dev, RDNA4_PPSMC_TRANSFER_DRAM2SMU, RDNA4_SMU_TABLE_OVERDRIVE, &arg) == RDNA4_SMU_RESP_FAILED);
    CHECK(dev.psp_smu.smu.od.reject_count == 3u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 3: GMC 12.0 MMHUB VMID 15 4-level Page Walk + PTE.DCC + Strict IOMMU/DMAR ---- */
static void setup_vmid15_4level_pt(rdna4_emu_device_t *dev,
                                   uint64_t gpu_va, uint64_t leaf_pte) {
    /* Place PDB2/PDB1/PDB0/PTB at VRAM offsets 0x400000..0x403000 */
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

    CHECK(rdna4_vram_write(&dev->pci, pdb2_off + (uint64_t)i_pdb2 * 8u, &pde2, 8u));
    CHECK(rdna4_vram_write(&dev->pci, pdb1_off + (uint64_t)i_pdb1 * 8u, &pde1, 8u));
    CHECK(rdna4_vram_write(&dev->pci, pdb0_off + (uint64_t)i_pdb0 * 8u, &pde0, 8u));
    CHECK(rdna4_vram_write(&dev->pci, ptb_off  + (uint64_t)i_ptb  * 8u, &leaf_pte, 8u));

    const uint64_t root_mc = RDNA4_VRAM_MC_BASE + pdb2_off;
    /* Program MMHUB VMID 15: depth=3 (4-level) | enable=1 -> cntl = (3<<1)|1 = 7 */
    rdna4_emu_mmio_write32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_LO + 15u * 2u, (uint32_t)root_mc);
    rdna4_emu_mmio_write32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_HI + 15u * 2u, (uint32_t)(root_mc >> 32));
    rdna4_emu_mmio_write32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_CNTL + 15u, 7u);
    /* Issue TLB invalidation for VMID 15 */
    rdna4_emu_mmio_write32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_INV_ENG0_REQ, (1u << 15));
    CHECK((rdna4_emu_mmio_read32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_INV_ENG0_ACK) & (1u << 15)) != 0u);
}

static void test_gmc_vmid15_dcc_and_strict_iommu(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));

    /* 1. Valid 4-level VMID 15 VRAM mapping WITH PTE.DCC (bit 58) */
    const uint64_t va_vram_dcc = 0x0000123456789000ULL;
    const uint64_t target_vram_mc = RDNA4_VRAM_MC_BASE + 0x02000000ULL;
    const uint64_t pte_vram_dcc = target_vram_mc | RDNA4_PTE_VALID | RDNA4_PTE_READABLE |
                                  RDNA4_PTE_WRITEABLE | RDNA4_PTE_DCC_GFX12 | RDNA4_PTE_IS_PTE;
    setup_vmid15_4level_pt(&dev, va_vram_dcc, pte_vram_dcc);

    rdna4_vm_walk_result_t wr;
    CHECK(rdna4_gmc_vm_walk(&dev.gmc, 15u, va_vram_dcc, true, "test/vmid15", &wr));
    CHECK(wr.ok && wr.levels_walked == 4u && wr.dcc_enabled && !wr.is_system);
    CHECK(wr.phys_addr == 0x02000000ULL);

    const uint64_t magic = 0x0123456789ABCDEFULL;
    uint64_t rb = 0u;
    CHECK(rdna4_gmc_vm_write(&dev.gmc, 15u, va_vram_dcc + 0x40u, &magic, sizeof(magic), "test/vmid15"));
    CHECK(rdna4_gmc_vm_read(&dev.gmc, 15u, va_vram_dcc + 0x40u, &rb, sizeof(rb), "test/vmid15"));
    CHECK(rb == magic);
    CHECK(dev.traps.total_recorded == 0u);

    /* 2. Negative: PTE.DCC (bit 58) set on SYSTEM memory MUST trap VM_DCC_SYSMEM! */
    uint8_t host_page[4096];
    memset(host_page, 0x5Au, sizeof(host_page));
    const uint64_t host_iova = 0x0000000100000000ULL;
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, host_iova, host_page, sizeof(host_page), true, true));

    const uint64_t va_bad_dcc_sys = 0x000012345678A000ULL;
    const uint64_t pte_bad_dcc_sys = host_iova | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM |
                                     RDNA4_PTE_READABLE | RDNA4_PTE_WRITEABLE | RDNA4_PTE_DCC_GFX12;
    setup_vmid15_4level_pt(&dev, va_bad_dcc_sys, pte_bad_dcc_sys);
    CHECK(!rdna4_gmc_vm_walk(&dev.gmc, 15u, va_bad_dcc_sys, false, "test/dcc-sys", &wr));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_VM_DCC_SYSMEM) == 1u);
    CHECK((rdna4_emu_mmio_read32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_L2_PF_STATUS) & 1u) != 0u);

    /* 3. Negative: PTE.DCC (bit 58) targeting VRAM beyond 16 GiB boundary MUST trap VM_DCC_OOB! */
    const uint64_t va_bad_dcc_oob = 0x000012345678B000ULL;
    const uint64_t pte_bad_dcc_oob = (RDNA4_VRAM_MC_BASE + (18ULL << 30)) | RDNA4_PTE_VALID |
                                     RDNA4_PTE_READABLE | RDNA4_PTE_DCC_GFX12;
    setup_vmid15_4level_pt(&dev, va_bad_dcc_oob, pte_bad_dcc_oob);
    CHECK(!rdna4_gmc_vm_walk(&dev.gmc, 15u, va_bad_dcc_oob, false, "test/dcc-oob", &wr));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_VM_DCC_OOB) == 1u);

    /* 4. Valid VMID 15 SYSTEM memory walk (no DCC) -> routes through IOMMU Domain 0 */
    const uint64_t va_sys_ok = 0x000012345678C000ULL;
    const uint64_t pte_sys_ok = host_iova | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM |
                                RDNA4_PTE_READABLE | RDNA4_PTE_WRITEABLE;
    setup_vmid15_4level_pt(&dev, va_sys_ok, pte_sys_ok);
    uint32_t sys_val = 0u;
    CHECK(rdna4_gmc_vm_read(&dev.gmc, 15u, va_sys_ok, &sys_val, sizeof(sys_val), "test/sys-ok"));
    CHECK(sys_val == 0x5A5A5A5Au);

    /* 5. VMID 0 PDB0 GART 2-level walk */
    const uint64_t gart_start = RDNA4_VRAM_MC_BASE + (16ULL << 30);
    const uint64_t pdb0_off = 0x00781000ULL;
    const uint64_t gart_pt_off = 0x00700000ULL;
    const uint64_t gart_pde = (RDNA4_VRAM_MC_BASE + gart_pt_off) | RDNA4_PTE_VALID;
    const uint64_t gart_pte = host_iova | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM |
                              RDNA4_PTE_READABLE | RDNA4_PTE_WRITEABLE;
    CHECK(rdna4_vram_write(&dev.pci, pdb0_off, &gart_pde, 8u));
    CHECK(rdna4_vram_write(&dev.pci, gart_pt_off, &gart_pte, 8u));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_LO, (uint32_t)(RDNA4_VRAM_MC_BASE + pdb0_off));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_HI, (uint32_t)((RDNA4_VRAM_MC_BASE + pdb0_off) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_START_LO, (uint32_t)(gart_start >> 12));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_START_HI, (uint32_t)((gart_start >> 12) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_END_LO, (uint32_t)((gart_start + (256ULL << 20)) >> 12));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_END_HI, (uint32_t)(((gart_start + (256ULL << 20)) >> 12) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_CNTL, (1u << 1) | 1u); /* 2-level PDB0 */

    uint32_t gart_rb = 0u;
    CHECK(rdna4_gmc_vm_read(&dev.gmc, 0u, gart_start, &gart_rb, sizeof(gart_rb), "test/gart"));
    CHECK(gart_rb == 0x5A5A5A5Au);

    /* 6. Strict IOMMU/DMAR traps: unmapped DMA, RO write, and post-unmap UAF! */
    uint32_t tmp = 0u;
    CHECK(!rdna4_iommu_dma_read(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, 0x0000000999990000ULL, &tmp, 4u, "test/unmapped"));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_IOMMU_UNMAPPED) == 1u);

    uint8_t ro_page[4096];
    memset(ro_page, 0x11u, sizeof(ro_page));
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, 0x200000000ULL, ro_page, 4096u, true, false));
    CHECK(!rdna4_iommu_dma_write(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, 0x200000000ULL, &tmp, 4u, "test/ro"));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_IOMMU_PERM) == 1u);

    /* Unmap host_iova and trigger DMA -> MUST trap IOMMU_UAF with exact IOVA! */
    CHECK(rdna4_iommu_unmap(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, host_iova));
    CHECK(!rdna4_gmc_vm_read(&dev.gmc, 15u, va_sys_ok, &sys_val, sizeof(sys_val), "test/uaf-access"));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_IOMMU_UAF) == 1u);
    CHECK(dev.traps.entries[dev.traps.count - 1u].address == host_iova);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 4: MES 12.1 Doorbells + UMQ/KCQ/GFX + Hang Injection + Isolated Single-Queue Reset ---- */
static void emit_release_mem64(rdna4_emu_device_t *dev, uint64_t ring_vram_off,
                               uint32_t *wptr, uint32_t ring_dws,
                               uint64_t fence_va, uint64_t fence_val) {
    const uint32_t mask = ring_dws - 1u;
    const uint32_t pkt[7] = {
        RDNA4_PM4_TYPE3(RDNA4_PM4_OP_RELEASE_MEM, 5u),
        0u, 0u,
        (uint32_t)(fence_va & 0xFFFFFFFFu),
        (uint32_t)(fence_va >> 32),
        (uint32_t)(fence_val & 0xFFFFFFFFu),
        (uint32_t)(fence_val >> 32),
    };
    for (uint32_t i = 0u; i < 7u; ++i) {
        const uint32_t idx = (*wptr + i) & mask;
        CHECK(rdna4_vram_write(&dev->pci, ring_vram_off + (uint64_t)idx * 4u, &pkt[i], 4u));
    }
    *wptr = (*wptr + 7u) & mask;
}

static void test_mes_rings_hang_and_isolated_reset(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, NULL));

    /* Configure MES scheduler ring at VRAM 0x01000000 (256 dwords = 4 MES slots) */
    const uint64_t mes_ring_off = 0x01000000ULL;
    const uint64_t mes_fence_off = 0x01010000ULL;
    CHECK(rdna4_mes_configure_sched_ring(&dev.mes, 0x0000u,
                                         RDNA4_VRAM_MC_BASE + mes_ring_off, 256u));

    /* Submit MES SET_HW_RSRC packet + ring BAR2 doorbell 0x0 */
    uint8_t mes_pkt[256];
    memset(mes_pkt, 0, sizeof(mes_pkt));
    wr_le32_buf(mes_pkt, 0u, 1u | (RDNA4_MES_OP_SET_HW_RSRC << 4) | (64u << 12));
    wr_le64_buf(mes_pkt, 200u, RDNA4_VRAM_MC_BASE + mes_fence_off);
    wr_le64_buf(mes_pkt, 208u, 0xCAFE0001ULL);
    CHECK(rdna4_vram_write(&dev.pci, mes_ring_off, mes_pkt, sizeof(mes_pkt)));
    CHECK(rdna4_emu_bar2_write(&dev, 0x0000u, 64u));

    uint64_t mes_fence_rb = 0u;
    CHECK(rdna4_vram_read(&dev.pci, mes_fence_off, &mes_fence_rb, 8u));
    CHECK(mes_fence_rb == 0xCAFE0001ULL && dev.mes.hw_rsrc_configured);

    /* Add 3 queues: GFX (qid=1), KCQ (qid=2), UMQ (qid=3) */
    const uint64_t q_ring_off[3]  = { 0x01100000ULL, 0x01110000ULL, 0x01120000ULL };
    const uint64_t q_fence_off[3] = { 0x01130000ULL, 0x01130010ULL, 0x01130020ULL };
    const uint32_t q_db[3]        = { 0x0100u, 0x0108u, 0x0110u };
    uint32_t wptr[3] = { 0u, 0u, 0u };

    CHECK(rdna4_mes_add_queue(&dev.mes, 1u, RDNA4_Q_GFX, 0u, q_db[0], RDNA4_VRAM_MC_BASE + q_ring_off[0], 256u));
    CHECK(rdna4_mes_add_queue(&dev.mes, 2u, RDNA4_Q_KCQ, 0u, q_db[1], RDNA4_VRAM_MC_BASE + q_ring_off[1], 256u));
    CHECK(rdna4_mes_add_queue(&dev.mes, 3u, RDNA4_Q_UMQ, 0u, q_db[2], RDNA4_VRAM_MC_BASE + q_ring_off[2], 256u));

    /* Baseline: all 3 queues advance 64-bit timeline fences to seq=1 */
    for (uint32_t q = 0u; q < 3u; ++q) {
        emit_release_mem64(&dev, q_ring_off[q], &wptr[q], 256u,
                           RDNA4_VRAM_MC_BASE + q_fence_off[q], 1000ULL + q);
        CHECK(rdna4_emu_bar2_write(&dev, q_db[q], wptr[q]));
        uint64_t f = 0u;
        CHECK(rdna4_vram_read(&dev.pci, q_fence_off[q], &f, 8u));
        CHECK(f == 1000ULL + q);
    }

    /* Inject hang ONLY on UMQ (qid=3); submit seq=2 to all 3 queues */
    CHECK(rdna4_mes_inject_queue_hang(&dev.mes, 3u, true));
    for (uint32_t q = 0u; q < 3u; ++q) {
        emit_release_mem64(&dev, q_ring_off[q], &wptr[q], 256u,
                           RDNA4_VRAM_MC_BASE + q_fence_off[q], 2000ULL + q);
        CHECK(rdna4_emu_bar2_write(&dev, q_db[q], wptr[q]));
    }
    uint64_t f0 = 0u, f1 = 0u, f2 = 0u;
    CHECK(rdna4_vram_read(&dev.pci, q_fence_off[0], &f0, 8u));
    CHECK(rdna4_vram_read(&dev.pci, q_fence_off[1], &f1, 8u));
    CHECK(rdna4_vram_read(&dev.pci, q_fence_off[2], &f2, 8u));
    /* Healthy peer queues GFX & KCQ kept advancing, while hung UMQ stayed frozen! */
    CHECK(f0 == 2000ULL && f1 == 2001ULL && f2 == 1002ULL);

    /* Submit MES_OP_RESET targeting ONLY qid=3 via MES scheduler ring */
    memset(mes_pkt, 0, sizeof(mes_pkt));
    wr_le32_buf(mes_pkt, 0u, 1u | (RDNA4_MES_OP_RESET << 4) | (64u << 12));
    wr_le32_buf(mes_pkt, 4u, 3u); /* target queue_id = 3 */
    wr_le64_buf(mes_pkt, 8u, RDNA4_VRAM_MC_BASE + mes_fence_off);
    wr_le64_buf(mes_pkt, 16u, 0xCAFE0002ULL);
    CHECK(rdna4_vram_write(&dev.pci, mes_ring_off + 256u, mes_pkt, sizeof(mes_pkt)));
    CHECK(rdna4_emu_bar2_write(&dev, 0x0000u, 128u));
    CHECK(rdna4_vram_read(&dev.pci, mes_fence_off, &mes_fence_rb, 8u));
    CHECK(mes_fence_rb == 0xCAFE0002ULL);

    /* Now submit seq=3 to UMQ and GFX: both advance cleanly! */
    emit_release_mem64(&dev, q_ring_off[0], &wptr[0], 256u, RDNA4_VRAM_MC_BASE + q_fence_off[0], 3000ULL);
    emit_release_mem64(&dev, q_ring_off[2], &wptr[2], 256u, RDNA4_VRAM_MC_BASE + q_fence_off[2], 3002ULL);
    CHECK(rdna4_emu_bar2_write(&dev, q_db[0], wptr[0]));
    CHECK(rdna4_emu_bar2_write(&dev, q_db[2], wptr[2]));
    CHECK(rdna4_vram_read(&dev.pci, q_fence_off[0], &f0, 8u));
    CHECK(rdna4_vram_read(&dev.pci, q_fence_off[2], &f2, 8u));
    CHECK(f0 == 3000ULL && f2 == 3002ULL);
    CHECK(dev.traps.total_recorded == 0u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 5: VCN 5.0 + GarnetHDAU Func 1 (1002:ab40) Independent IOMMU Domain ---- */
static void test_vcn5_and_hdau_independent_iommu(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_32G_FULL_BAR, NULL));

    /* VCN 5.0 power up via SMU + ring job fence writeback */
    CHECK(smu_send(&dev, RDNA4_PPSMC_POWER_UP_VCN, 0u, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(rdna4_emu_mmio_read32(&dev, RDNA4_VCN0_BASE + RDNA4_VCN_STATUS) == 1u);
    const uint64_t vcn_fence_mc = RDNA4_VRAM_MC_BASE + 0x03000000ULL;
    rdna4_emu_mmio_write32(&dev, RDNA4_VCN0_BASE + RDNA4_VCN_FENCE_LO, (uint32_t)vcn_fence_mc);
    rdna4_emu_mmio_write32(&dev, RDNA4_VCN0_BASE + RDNA4_VCN_FENCE_HI, (uint32_t)(vcn_fence_mc >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_VCN0_BASE + RDNA4_VCN_FENCE_VAL, 0x55AA7788u);
    rdna4_emu_mmio_write32(&dev, RDNA4_VCN0_BASE + RDNA4_VCN_RB_WPTR, 16u);
    uint32_t vcn_f = 0u;
    CHECK(rdna4_vram_read(&dev.pci, 0x03000000ULL, &vcn_f, 4u));
    CHECK(vcn_f == 0x55AA7788u && dev.vcn_hdau.vcn.jobs_completed == 1u);

    /* GarnetHDAU Func 1 PCI IDs (1002:ab40) */
    CHECK(rdna4_emu_pci_cfg_read(&dev, 1u, 0x00u, 4u) == 0xAB401002u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_GCTL, 1u, 4u);
    CHECK((rdna4_emu_hdau_bar0_read(&dev, RDNA4_HDA_REG_STATESTS, 2u) & 1u) != 0u);

    /* Map CORB/RIRB/BDL/PCM strictly in Domain 1 (HDAU), and a GPU-only buffer in Domain 0 */
    uint8_t bdl_buf[64], pcm_buf[4096], gpu_only_buf[4096];
    memset(bdl_buf, 0, sizeof(bdl_buf));
    memset(pcm_buf, 0x3Cu, sizeof(pcm_buf));
    memset(gpu_only_buf, 0x99u, sizeof(gpu_only_buf));

    const uint64_t hda_bdl_iova = 0x0000000500001000ULL;
    const uint64_t hda_pcm_iova = 0x0000000500002000ULL;
    const uint64_t gpu_secret_iova = 0x0000000600000000ULL;

    wr_le64_buf(bdl_buf, 0u, hda_pcm_iova);
    wr_le32_buf(bdl_buf, 8u, sizeof(pcm_buf));
    wr_le32_buf(bdl_buf, 12u, 1u); /* IOC */

    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_HDAU, hda_bdl_iova, bdl_buf, sizeof(bdl_buf), true, false));
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_HDAU, hda_pcm_iova, pcm_buf, sizeof(pcm_buf), true, false));
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, gpu_secret_iova, gpu_only_buf, sizeof(gpu_only_buf), true, true));

    /* Start HDA stream 0 and advance DMA in Domain 1 -> succeeds with zero traps */
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_BDPL, (uint32_t)hda_bdl_iova, 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_BDPU, (uint32_t)(hda_bdl_iova >> 32), 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_CBL, 196608u, 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_CTL, 0x00100002u, 4u); /* RUN */
    CHECK(rdna4_hdau_step_dma(&dev.vcn_hdau, 24576u));
    CHECK(rdna4_emu_hdau_bar0_read(&dev, RDNA4_HDA_REG_SD0_LPIB, 4u) == 24576u);
    CHECK(dev.traps.total_recorded == 0u);

    /* Negative: Func 1 (Domain 1) trying to DMA-read GPU Func 0's Domain 0 IOVA MUST trap CROSS_DOMAIN! */
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_BDPL, (uint32_t)gpu_secret_iova, 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_BDPU, (uint32_t)(gpu_secret_iova >> 32), 4u);
    CHECK(!rdna4_hdau_step_dma(&dev.vcn_hdau, 24576u));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_IOMMU_CROSS_DOMAIN) == 1u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 6: S3 D3cold -> D0 Full Register Reset & VRAM Loss/Poison Recovery ---- */
static void test_s3_d3cold_vram_loss_recovery(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, NULL));

    /* Write VRAM sentinel and power on DOMAIN1 + pin UCLK */
    const uint32_t sentinel = 0x13572468u;
    CHECK(rdna4_emu_bar0_write(&dev, 0x00500000ULL, &sentinel, 4u));
    rdna4_emu_mmio_write32(&dev, RDNA4_DMU_SEG2_BASE + 0x0082u, 1u); /* DOMAIN1_PG_CONFIG FORCEON */
    CHECK((rdna4_emu_mmio_read32(&dev, RDNA4_DMU_SEG2_BASE + 0x0083u) & 0xC0000000u) == 0u);
    CHECK(smu_send(&dev, RDNA4_PPSMC_SET_HARD_MIN_BY_FREQ, (RDNA4_PPCLK_UCLK << 16) | 1250u, NULL) == RDNA4_SMU_RESP_OK);

    /* Enter S3 D3cold with VRAM eviction/poisoning (0xDEADBEEF) */
    rdna4_emu_s3_enter_d3cold(&dev, true, 0xDEADBEEFu);
    CHECK(rdna4_emu_pci_cfg_read(&dev, 0u, 0x00u, 4u) == 0xFFFFFFFFu);
    CHECK(rdna4_emu_mmio_read32(&dev, RDNA4_REG_RCC_CONFIG_MEMSIZE) == 0xFFFFFFFFu);

    /* Resume D0 */
    rdna4_emu_s3_resume_d0(&dev);
    CHECK(dev.s3_cycle_count == 1u);
    CHECK(rdna4_emu_pci_cfg_read(&dev, 0u, 0x00u, 4u) == 0x75501002u);

    /* Verify full volatile register reset & VRAM loss (poison reads back 0xDEADBEEF) */
    CHECK((rdna4_emu_mmio_read32(&dev, RDNA4_DMU_SEG2_BASE + 0x0083u) & 0xC0000000u) == 0x80000000u);
    CHECK(!dev.psp_smu.smu.uclk_pinned);
    uint32_t after_s3 = 0u;
    CHECK(rdna4_emu_bar0_read(&dev, 0x00500000ULL, &after_s3, 4u));
    CHECK(after_s3 == 0xDEADBEEFu);

    /* Cold re-init writes fresh data cleanly */
    const uint32_t fresh = 0x2026CAFEu;
    CHECK(rdna4_emu_bar0_write(&dev, 0x00500000ULL, &fresh, 4u));
    CHECK(rdna4_emu_bar0_read(&dev, 0x00500000ULL, &after_s3, 4u));
    CHECK(after_s3 == fresh);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 7: Garnet pure-C dp_aux_transport.h + QEMU Plugin Wrapper Selftest ---- */
typedef struct aux_bridge_ctx {
    rdna4_emu_device_t *dev;
    uint64_t            now_us;
} aux_bridge_ctx_t;

static uint32_t aux_cb_read(void *c, uint32_t off) {
    aux_bridge_ctx_t *b = (aux_bridge_ctx_t *)c;
    return rdna4_dcn4_read_seg(&b->dev->dcn, 2u, off);
}
static int aux_cb_write(void *c, uint32_t off, uint32_t val) {
    aux_bridge_ctx_t *b = (aux_bridge_ctx_t *)c;
    return rdna4_dcn4_write_seg(&b->dev->dcn, 2u, off, val) ? 1 : 0;
}
static uint64_t aux_cb_now(void *c) {
    aux_bridge_ctx_t *b = (aux_bridge_ctx_t *)c;
    return b->now_us;
}
static void aux_cb_delay(void *c, uint32_t us) {
    aux_bridge_ctx_t *b = (aux_bridge_ctx_t *)c;
    b->now_us += us;
}

static void test_dp_aux_transport_and_qemu_wrapper(void) {
    /* 1. Exercise Garnet's real dp_aux_transport.h against virtual rdna4_dcn4 AUX engine */
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, NULL));
    const rdna4_edid_spec_t dp_spec = {
        .mfg_id = 0x1E6Du, .product_code = 0x5B99u, .serial_number = 0x1001u,
        .monitor_name = "GARNET-DP240",
        .width = 2560u, .height = 1600u, .refresh_hz = 240u, .pixel_clock_khz = 1100000u,
        .bpc = 10u, .total_blocks = 2u, .hdr10 = true, .vrr = true,
        .vrr_min_hz = 48u, .vrr_max_hz = 240u, .dsc_12 = true,
    };
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &dp_spec, RDNA4_FRL_NONE));
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);

    aux_bridge_ctx_t ab = { .dev = &dev, .now_us = 1000u };
    rdna4_aux_session sess;
    memset(&sess, 0, sizeof(sess));
    sess.io.cookie = &ab;
    sess.io.read = aux_cb_read;
    sess.io.write = aux_cb_write;
    sess.io.now = aux_cb_now;
    sess.io.delay = aux_cb_delay;
    sess.inst = 0u;
    sess.hpd = 0u;
    sess.deadline = 50000u;

    rdna4_dpcd_snapshot snap;
    memset(&snap, 0, sizeof(snap));
    CHECK(rdna4_aux_dpcd_probe_checked(&sess, &snap, NULL, NULL) == RDNA4_AUX_OK);
    CHECK(snap.config[0] == 0x1Eu); /* HBR3 */
    CHECK((snap.config[1] & 0x1Fu) == 4u); /* 4 lanes */
    CHECK(snap.lanes[0] == 0x77u && snap.lanes[1] == 0x77u);
    CHECK(dev.traps.total_recorded == 0u);
    rdna4_emu_destroy(&dev);

    /* 2. Run QEMU PCIe wrapper CI selftest */
    CHECK(garnet_qemu_mock_selftest() == 0);
}

static void test_dcn4_hubp_vmid15_fetch_and_revert(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));

    /* Enable OTG0 so HUBP0 commits on frame ticks. */
    const uint32_t otg0_cntl = RDNA4_DMU_SEG2_BASE + 0x1B43u;
    const uint32_t otg0_lock = RDNA4_DMU_SEG2_BASE + 0x1B89u;
    const uint32_t hubp0_cntl = RDNA4_DMU_SEG2_BASE + 0x05F4u;
    const uint32_t hubp0_vmid = RDNA4_DMU_SEG2_BASE + 0x0609u;
    const uint32_t hubp0_lo   = RDNA4_DMU_SEG2_BASE + 0x060Au;
    const uint32_t hubp0_hi   = RDNA4_DMU_SEG2_BASE + 0x060Bu;
    const uint32_t hubp0_sctl = RDNA4_DMU_SEG2_BASE + 0x0612u;
    const uint32_t hubp0_elo  = RDNA4_DMU_SEG2_BASE + 0x061Cu;
    const uint32_t hubp0_ehi  = RDNA4_DMU_SEG2_BASE + 0x061Du;

    rdna4_emu_mmio_write32(&dev, otg0_cntl, 1u);

    /* 1. 4-level VMID 15 VRAM translation with PTE.DCC=0 */
    const uint64_t va_linear = 0x0000001000000000ULL;
    const uint64_t vram_off0 = 0x01000000ULL;
    const uint64_t pte_nodcc = (RDNA4_VRAM_MC_BASE + vram_off0) | RDNA4_PTE_VALID |
                               RDNA4_PTE_READABLE | RDNA4_PTE_IS_PTE;
    setup_vmid15_4level_pt(&dev, va_linear, pte_nodcc);

    rdna4_emu_mmio_write32(&dev, otg0_lock, 1u);
    rdna4_emu_mmio_write32(&dev, hubp0_vmid, 15u);
    rdna4_emu_mmio_write32(&dev, hubp0_sctl, 0u);
    rdna4_emu_mmio_write32(&dev, hubp0_hi, (uint32_t)(va_linear >> 32));
    rdna4_emu_mmio_write32(&dev, hubp0_lo, (uint32_t)va_linear);
    rdna4_emu_mmio_write32(&dev, otg0_lock, 0u);

    CHECK(dev.dcn.pipes[0].active_vmid == 15u);
    CHECK(dev.dcn.pipes[0].last_vm_walk_ok);
    CHECK(!dev.dcn.pipes[0].last_vm_dcc);
    CHECK(dev.dcn.pipes[0].last_vm_phys_addr == vram_off0);
    CHECK(dev.dcn.pipes[0].vm_fault_count == 0u);
    CHECK(dev.traps.total_recorded == 0u);
    const uint64_t earliest0 =
        (uint64_t)rdna4_emu_mmio_read32(&dev, hubp0_elo) |
        ((uint64_t)rdna4_emu_mmio_read32(&dev, hubp0_ehi) << 32);
    CHECK(earliest0 == va_linear);

    /* 2. 4-level VMID 15 VRAM translation with PTE.DCC=1 + SW_64KB_2D + MCACHEID_CONFIG + PRIMARY_SURFACE_DCC_EN=1 */
    const uint32_t hubp0_tile   = RDNA4_DMU_SEG2_BASE + 0x05E7u;
    const uint32_t hubp0_msplit = RDNA4_DMU_SEG2_BASE + 0x05EAu;
    const uint32_t hubp0_mcache = RDNA4_DMU_SEG2_BASE + 0x05FBu;
    const uint64_t va_dcc = 0x0000001000001000ULL;
    const uint64_t vram_off1 = 0x01800000ULL;
    const uint64_t pte_dcc = (RDNA4_VRAM_MC_BASE + vram_off1) | RDNA4_PTE_VALID |
                             RDNA4_PTE_READABLE | RDNA4_PTE_DCC_GFX12 | RDNA4_PTE_IS_PTE;
    setup_vmid15_4level_pt(&dev, va_dcc, pte_dcc);

    rdna4_emu_mmio_write32(&dev, otg0_lock, 1u);
    rdna4_emu_mmio_write32(&dev, hubp0_tile, 3u); /* SW_64KB_2D */
    rdna4_emu_mmio_write32(&dev, hubp0_mcache, 0xFFFF0100u); /* first=0, second=1 */
    rdna4_emu_mmio_write32(&dev, hubp0_msplit, 0xFFFF0780u); /* split=1920 */
    rdna4_emu_mmio_write32(&dev, hubp0_vmid, 15u);
    rdna4_emu_mmio_write32(&dev, hubp0_sctl, 2u); /* PRIMARY_SURFACE_DCC_EN */
    rdna4_emu_mmio_write32(&dev, hubp0_hi, (uint32_t)(va_dcc >> 32));
    rdna4_emu_mmio_write32(&dev, hubp0_lo, (uint32_t)va_dcc);
    rdna4_emu_mmio_write32(&dev, otg0_lock, 0u);
    rdna4_emu_tick_frame(&dev);

    CHECK(dev.dcn.pipes[0].active_vmid == 15u);
    CHECK(dev.dcn.pipes[0].tiling_sw_mode == 3u);
    CHECK(dev.dcn.pipes[0].dcc_enabled);
    CHECK(dev.dcn.pipes[0].mcache_id_config == 0xFFFF0100u);
    CHECK(dev.dcn.pipes[0].mcache_split_coord == 0xFFFF0780u);
    CHECK(dev.dcn.pipes[0].last_vm_walk_ok);
    CHECK(dev.dcn.pipes[0].last_vm_dcc);
    CHECK(dev.dcn.pipes[0].last_vm_phys_addr == vram_off1);
    CHECK(dev.traps.total_recorded == 0u);

    /* 2b. Negative: DCC_EN=1 with VMID=0 fails closed (underflow sticky set, EARLIEST_INUSE preserved). */
    rdna4_emu_mmio_write32(&dev, otg0_lock, 1u);
    rdna4_emu_mmio_write32(&dev, hubp0_vmid, 0u);
    rdna4_emu_mmio_write32(&dev, hubp0_sctl, 2u);
    rdna4_emu_mmio_write32(&dev, hubp0_hi, (uint32_t)((RDNA4_VRAM_MC_BASE + vram_off1) >> 32));
    rdna4_emu_mmio_write32(&dev, hubp0_lo, (uint32_t)(RDNA4_VRAM_MC_BASE + vram_off1));
    rdna4_emu_mmio_write32(&dev, otg0_lock, 0u);
    CHECK(!dev.dcn.pipes[0].last_vm_walk_ok);
    CHECK((rdna4_emu_mmio_read32(&dev, hubp0_cntl) & 0x10000000u) != 0u);
    rdna4_emu_mmio_write32(&dev, hubp0_cntl, 0x80000000u); /* clear underflow before next check */

    /* 3. Negative: PTE.DCC on SYSTEM memory traps VM_DCC_SYSMEM and flags HUBP fault */
    uint8_t sys_page[4096];
    memset(sys_page, 0xA5u, sizeof(sys_page));
    const uint64_t host_iova = 0x0000000180000000ULL;
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, host_iova, sys_page, sizeof(sys_page), true, false));
    const uint64_t va_bad_sys = 0x0000001000002000ULL;
    const uint64_t pte_bad_sys = host_iova | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM |
                                 RDNA4_PTE_READABLE | RDNA4_PTE_DCC_GFX12;
    setup_vmid15_4level_pt(&dev, va_bad_sys, pte_bad_sys);

    rdna4_emu_mmio_write32(&dev, otg0_lock, 1u);
    rdna4_emu_mmio_write32(&dev, hubp0_vmid, 15u);
    rdna4_emu_mmio_write32(&dev, hubp0_hi, (uint32_t)(va_bad_sys >> 32));
    rdna4_emu_mmio_write32(&dev, hubp0_lo, (uint32_t)va_bad_sys);
    rdna4_emu_mmio_write32(&dev, otg0_lock, 0u);

    CHECK(!dev.dcn.pipes[0].last_vm_walk_ok);
    CHECK(dev.dcn.pipes[0].vm_fault_count == 1u);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_VM_DCC_SYSMEM) == 1u);
    CHECK((rdna4_emu_mmio_read32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_L2_PF_STATUS) & 1u) != 0u);
    CHECK((rdna4_emu_mmio_read32(&dev, hubp0_cntl) & 0x10000000u) != 0u);
    /* EARLIEST_INUSE must remain on the last valid surface (va_dcc). */
    const uint64_t earliest_after_fault =
        (uint64_t)rdna4_emu_mmio_read32(&dev, hubp0_elo) |
        ((uint64_t)rdna4_emu_mmio_read32(&dev, hubp0_ehi) << 32);
    CHECK(earliest_after_fault == va_dcc);

    /* 4. Clean recovery: clear fault + underflow and atomically revert to VMID=0 physical MC */
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_L2_PF_STATUS, 0u);
    rdna4_emu_mmio_write32(&dev, hubp0_cntl, 0x80000000u); /* HUBP_UNDERFLOW_CLEAR */
    const uint64_t phys_mc = RDNA4_VRAM_MC_BASE + 0x02000000ULL;
    rdna4_emu_mmio_write32(&dev, otg0_lock, 1u);
    rdna4_emu_mmio_write32(&dev, hubp0_tile, 0u);
    rdna4_emu_mmio_write32(&dev, hubp0_mcache, 0xFFFFFFFFu);
    rdna4_emu_mmio_write32(&dev, hubp0_msplit, 0xFFFFFFFFu);
    rdna4_emu_mmio_write32(&dev, hubp0_vmid, 0u);
    rdna4_emu_mmio_write32(&dev, hubp0_sctl, 0u);
    rdna4_emu_mmio_write32(&dev, hubp0_hi, (uint32_t)(phys_mc >> 32));
    rdna4_emu_mmio_write32(&dev, hubp0_lo, (uint32_t)phys_mc);
    rdna4_emu_mmio_write32(&dev, otg0_lock, 0u);
    rdna4_emu_tick_frame(&dev);

    CHECK(dev.dcn.pipes[0].active_vmid == 0u);
    CHECK(dev.dcn.pipes[0].tiling_sw_mode == 0u);
    CHECK(!dev.dcn.pipes[0].dcc_enabled);
    CHECK(dev.dcn.pipes[0].mcache_id_config == 0xFFFFFFFFu);
    CHECK(dev.dcn.pipes[0].mcache_split_coord == 0xFFFFFFFFu);
    CHECK(dev.dcn.pipes[0].last_vm_walk_ok);
    CHECK(dev.dcn.pipes[0].last_vm_phys_addr == phys_mc);
    CHECK((rdna4_emu_mmio_read32(&dev, hubp0_cntl) & 0x70000000u) == 0u);
    const uint64_t earliest_reverted =
        (uint64_t)rdna4_emu_mmio_read32(&dev, hubp0_elo) |
        ((uint64_t)rdna4_emu_mmio_read32(&dev, hubp0_ehi) << 32);
    CHECK(earliest_reverted == phys_mc);

    rdna4_emu_destroy(&dev);
}

static void test_applevtd_multislot_gart_s3_and_dual_func_dmar(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));

    /* 1. Expanded 1 GiB VMID 0 PDB0 GART with concurrent multi-slot IOVAs (Domain 0). */
    const uint64_t gart_start = RDNA4_VRAM_MC_BASE + (16ULL << 30);
    const uint64_t gart_size  = 1024ULL << 20; /* 1 GiB expanded VMID 0 GART */
    const uint64_t pdb0_off   = 0x00901000ULL;
    const uint64_t pt0_off    = 0x00700000ULL; /* Slot 0 PTB (2 MiB cover) */
    const uint64_t pt1_off    = 0x00701000ULL; /* Slot 1 PTB (+16 MiB = PDE index 8) */

    uint8_t gpu_buf0[4096], gpu_buf1[4096];
    memset(gpu_buf0, 0x33u, sizeof(gpu_buf0));
    memset(gpu_buf1, 0x77u, sizeof(gpu_buf1));
    const uint64_t gpu_iova0 = 0x0000000300000000ULL;
    const uint64_t gpu_iova1 = 0x0000000300010000ULL;
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, gpu_iova0, gpu_buf0, sizeof(gpu_buf0), true, true));
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, gpu_iova1, gpu_buf1, sizeof(gpu_buf1), true, true));

    const uint64_t pde0 = (RDNA4_VRAM_MC_BASE + pt0_off) | RDNA4_PTE_VALID;
    const uint64_t pde8 = (RDNA4_VRAM_MC_BASE + pt1_off) | RDNA4_PTE_VALID;
    const uint64_t pte0 = gpu_iova0 | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM | RDNA4_PTE_READABLE | RDNA4_PTE_WRITEABLE;
    const uint64_t pte1 = gpu_iova1 | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM | RDNA4_PTE_READABLE | RDNA4_PTE_WRITEABLE;
    CHECK(rdna4_vram_write(&dev.pci, pdb0_off + 0u * 8u, &pde0, 8u));
    CHECK(rdna4_vram_write(&dev.pci, pdb0_off + 8u * 8u, &pde8, 8u));
    CHECK(rdna4_vram_write(&dev.pci, pt0_off, &pte0, 8u));
    CHECK(rdna4_vram_write(&dev.pci, pt1_off, &pte1, 8u));

    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_LO, (uint32_t)(RDNA4_VRAM_MC_BASE + pdb0_off));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_HI, (uint32_t)((RDNA4_VRAM_MC_BASE + pdb0_off) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_START_LO, (uint32_t)(gart_start >> 12));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_START_HI, (uint32_t)((gart_start >> 12) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_END_LO, (uint32_t)((gart_start + gart_size - 1ULL) >> 12));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_END_HI, (uint32_t)(((gart_start + gart_size - 1ULL) >> 12) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_CNTL, (1u << 1) | 1u);

    uint32_t v0 = 0u, v1 = 0u;
    CHECK(rdna4_gmc_vm_read(&dev.gmc, 0u, gart_start, &v0, 4u, "test/slot0"));
    CHECK(rdna4_gmc_vm_read(&dev.gmc, 0u, gart_start + (16ULL << 20), &v1, 4u, "test/slot1"));
    CHECK(v0 == 0x33333333u && v1 == 0x77777777u);
    CHECK(dev.traps.total_recorded == 0u);

    /* 2. Zero physical-bypass trap on Func 0 (raw DRAM phys != IOVA MUST trap IOMMU_UNMAPPED). */
    const uint64_t raw_phys_bypass = 0x000000007F000000ULL;
    const uint64_t pte_bypass = raw_phys_bypass | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM | RDNA4_PTE_READABLE;
    CHECK(rdna4_vram_write(&dev.pci, pt0_off + 8u, &pte_bypass, 8u));
    CHECK(!rdna4_gmc_vm_read(&dev.gmc, 0u, gart_start + 4096u, &v0, 4u, "test/phys-bypass-f0"));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_IOMMU_UNMAPPED) == 1u);

    /* 3. PCI Func 1 (GarnetHDAU) independent IOMMU domain: valid BDL+PCM succeeds, raw phys traps UNMAPPED. */
    uint8_t bdl[4096], pcm[24576];
    memset(bdl, 0, sizeof(bdl));
    memset(pcm, 0x42u, sizeof(pcm));
    const uint64_t hdau_bdl_iova = 0x0000000090000000ULL;
    const uint64_t hdau_pcm_iova = 0x0000000090100000ULL;
    wr_le64_buf(bdl, 0u, hdau_pcm_iova);
    wr_le32_buf(bdl, 8u, (uint32_t)sizeof(pcm));
    wr_le32_buf(bdl, 12u, 1u);
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_HDAU, hdau_bdl_iova, bdl, sizeof(bdl), true, false));
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_HDAU, hdau_pcm_iova, pcm, sizeof(pcm), true, false));

    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_GCTL, 1u, 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_BDPL, (uint32_t)hdau_bdl_iova, 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_BDPU, (uint32_t)(hdau_bdl_iova >> 32), 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_CBL, (uint32_t)sizeof(pcm), 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_LVI, 0u, 2u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_CTL, 2u, 4u); /* RUN=1 */
    CHECK(rdna4_hdau_step_dma(&dev.vcn_hdau, (uint32_t)sizeof(pcm)));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_IOMMU_CROSS_DOMAIN) == 0u);

    /* Func 1 attempting raw physical bypass MUST trap IOMMU_UNMAPPED. */
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_BDPL, (uint32_t)raw_phys_bypass, 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_BDPU, (uint32_t)(raw_phys_bypass >> 32), 4u);
    CHECK(!rdna4_hdau_step_dma(&dev.vcn_hdau, (uint32_t)sizeof(pcm)));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_IOMMU_UNMAPPED) == 2u);

    /* 4. S3 suspend IOVA eviction -> stale IOVA access traps IOMMU_UAF; post-wake fresh IOVA succeeds cleanly. */
    CHECK(rdna4_iommu_unmap(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, gpu_iova0));
    CHECK(!rdna4_gmc_vm_read(&dev.gmc, 0u, gart_start, &v0, 4u, "test/stale-s3-iova"));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_IOMMU_UAF) == 1u);

    rdna4_emu_s3_enter_d3cold(&dev, true, 0xDEADBEEFu);
    rdna4_emu_s3_resume_d0(&dev);

    const uint64_t fresh_iova = 0x0000000400000000ULL;
    memset(gpu_buf0, 0x99u, sizeof(gpu_buf0));
    CHECK(rdna4_iommu_map(&dev.gmc, RDNA4_IOMMU_DOMAIN_GPU, fresh_iova, gpu_buf0, sizeof(gpu_buf0), true, true));
    const uint64_t pte_fresh = fresh_iova | RDNA4_PTE_VALID | RDNA4_PTE_SYSTEM | RDNA4_PTE_READABLE | RDNA4_PTE_WRITEABLE;
    CHECK(rdna4_vram_write(&dev.pci, pdb0_off, &pde0, 8u));
    CHECK(rdna4_vram_write(&dev.pci, pt0_off, &pte_fresh, 8u));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_LO, (uint32_t)(RDNA4_VRAM_MC_BASE + pdb0_off));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_HI, (uint32_t)((RDNA4_VRAM_MC_BASE + pdb0_off) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_START_LO, (uint32_t)(gart_start >> 12));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_START_HI, (uint32_t)((gart_start >> 12) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_END_LO, (uint32_t)((gart_start + gart_size - 1ULL) >> 12));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_END_HI, (uint32_t)(((gart_start + gart_size - 1ULL) >> 12) >> 32));
    rdna4_emu_mmio_write32(&dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_CNTL, (1u << 1) | 1u);
    CHECK(rdna4_gmc_vm_read(&dev.gmc, 0u, gart_start, &v0, 4u, "test/post-s3-fresh"));
    CHECK(v0 == 0x99999999u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 10: DCN 4.01 HPO HDMI 2.1 FRL Clock/PHY/SOCCLK Ordering Invariant Traps ---- */
static uint32_t frl_emu_rd_seg(void *cookie, uint32_t seg, uint32_t off) {
    rdna4_emu_device_t *dev = (rdna4_emu_device_t *)cookie;
    return rdna4_dcn4_read_seg(&dev->dcn, seg, off);
}

static bool frl_emu_wr_seg(void *cookie, uint32_t seg, uint32_t off, uint32_t val) {
    rdna4_emu_device_t *dev = (rdna4_emu_device_t *)cookie;
    return rdna4_dcn4_write_seg(&dev->dcn, seg, off, val);
}

static void frl_emu_delay_us(void *cookie, uint32_t us) {
    (void)cookie;
    (void)us;
}

static void test_dcn4_hpo_frl_clock_order_traps(void) {
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_DTBCLK_UNCLOCKED), "dtbclk-unclocked") == 0);
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_HPO_CLOCK_ORDER), "hpo-clock-order") == 0);

    /* 1. Negative: DTBCLK_P_CNTL with SRC_SEL=2 (unclocked DTBCLK0) + EN=1 MUST trap */
    {
        rdna4_emu_device_t dev;
        CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));

        const uint32_t bad_otg0 =
            (DCN41_DTBCLK_P_SRC_DTBCLK0 << DCN41_DTBCLK_P_SRC_SHIFT(0u)) |
            DCN41_DTBCLK_P_EN_MASK(0u);
        CHECK(!rdna4_dcn4_write_seg(&dev.dcn, 1u, DCN41_SEG1_DTBCLK_P_CNTL, bad_otg0));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_DTBCLK_UNCLOCKED) == 1u);
        CHECK(dev.traps.strict_fatal_latched);

        /* Also catches non-zero OTG instances (e.g. OTG2) via BAR5 MMIO dispatch */
        const uint32_t bad_otg2 =
            (DCN41_DTBCLK_P_SRC_DTBCLK0 << DCN41_DTBCLK_P_SRC_SHIFT(2u)) |
            DCN41_DTBCLK_P_EN_MASK(2u);
        rdna4_emu_mmio_write32(&dev, RDNA4_DMU_SEG1_BASE + DCN41_SEG1_DTBCLK_P_CNTL, bad_otg2);
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_DTBCLK_UNCLOCKED) == 2u);

        /* Valid DPREFCLK (src=0) + EN=1 succeeds without trapping */
        rdna4_trap_log_reset(&dev.traps);
        const uint32_t good_otg1 =
            (DCN41_DTBCLK_P_SRC_DPREFCLK << DCN41_DTBCLK_P_SRC_SHIFT(1u)) |
            DCN41_DTBCLK_P_EN_MASK(1u);
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 1u, DCN41_SEG1_DTBCLK_P_CNTL, good_otg1));
        CHECK(dev.traps.total_recorded == 0u);
        rdna4_emu_destroy(&dev);
    }

    /* 2. Negative: HDMICHARCLK0_EN=1 or PHYxSYMCLK->PHYD18CLK before PHY FRL enable MUST trap */
    {
        rdna4_emu_device_t dev;
        CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));

        const uint32_t char_on_phy1 =
            (1u << DCN41_HDMICHARCLK0_SRC_SEL_SHIFT) | DCN41_HDMICHARCLK0_EN_MASK;
        CHECK(!rdna4_dcn4_write_seg(&dev.dcn, 2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL, char_on_phy1));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 1u);

        const uint32_t physym_d18 =
            (DCN41_PHYSYMCLK_SRC_PHYD18CLK << DCN41_PHYSYMCLK_SRC_SEL_SHIFT) |
            DCN41_PHYSYMCLK_EN_MASK;
        CHECK(!rdna4_dcn4_write_seg(&dev.dcn, 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 1u, physym_d18));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 2u);

        const uint32_t phy_mux_frl = DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL;
        CHECK(!rdna4_dcn4_write_seg(&dev.dcn, 2u,
                                    DCN41_SEG2_PHY_MUX0_CONTROL + 1u * DCN41_SEG2_PHY_MUX_STRIDE,
                                    phy_mux_frl));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 3u);

        /* Calling dcn41_hpo_hdmi_enable_char_clocks() before PHY enable fails closed */
        struct dcn41_hdmi_frl_io io = { &dev, frl_emu_rd_seg, frl_emu_wr_seg, frl_emu_delay_us };
        CHECK(dcn41_hpo_hdmi_enable_char_clocks(&io, 1u) == DCN41_FRL_E_IO);
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 4u);

        rdna4_emu_destroy(&dev);
    }

    /* 3. Negative: HPO HDMI Seg3 MMIO while HPO_SOCCLK [5:4] is gated MUST trap */
    {
        rdna4_emu_device_t dev;
        CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));

        /* Ungate DISPCLK/STREAMCLK/CHARCLK (0x3303) but leave HPO_SOCCLK [5:4] gated */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HPO_TOP_CLOCK_CONTROL, 0x00003303u));
        CHECK(dev.traps.total_recorded == 0u);

        CHECK(!rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL,
                                    DCN41_HDMI_LE_CLK_EN_MASK));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 1u);

        CHECK(rdna4_dcn4_read_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL) ==
              0xFFFFFFFFu);
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 2u);

        rdna4_emu_destroy(&dev);
    }

    /* 4. Negative: Premature teardown (gating HPO_TOP or killing PHY before unmuxing char/physym) */
    {
        rdna4_emu_device_t dev;
        CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));
        struct dcn41_hdmi_frl_io io = { &dev, frl_emu_rd_seg, frl_emu_wr_seg, frl_emu_delay_us };

        CHECK(dcn41_hpo_hdmi_enable_stream_clocks(&io, 1u) == DCN41_FRL_OK);
        CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 1u, true));
        CHECK(dcn41_hpo_hdmi_enable_char_clocks(&io, 1u) == DCN41_FRL_OK);
        CHECK(dev.traps.total_recorded == 0u);

        /* (a) Gating HPO_TOP_CLOCK_CONTROL while HDMICHARCLK0 & PHY are active MUST trap */
        CHECK(!rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HPO_TOP_CLOCK_CONTROL, 0x00003303u));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 1u);

        /* (b) Disabling PHY while HDMICHARCLK0_EN=1 MUST trap */
        CHECK(!rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 1u, false));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 2u);

        /* (c) Disabling PHY after clearing HDMICHARCLK0_EN but leaving PHYxSYMCLK=PHYD18CLK traps */
        CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 1u, true));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL, 0u));
        CHECK(!rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 1u, false));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 3u);

        /* (d) Disabling PHY after clearing HDMICHARCLK0 & PHYxSYMCLK while PHY_MUX1=HDMI_FRL traps */
        CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 1u, true));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 1u, 0u));
        CHECK(!rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 1u, false));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 4u);

        /* (e) Writing 1-based LTP nibble >= 8 into HDMI_FRL_ENC_CONFIG during training MUST trap */
        const uint32_t bad_ltp_cfg =
            DCN41_HDMI_FRL_CFG_LANE_COUNT_4_MASK | DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK |
            (5u << 16) | (6u << 20) | (7u << 24) | (8u << 28);
        CHECK(!rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG, bad_ltp_cfg));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_CLOCK_ORDER) == 5u);

        rdna4_emu_destroy(&dev);
    }

    /* 5. Positive: Full real dcn41_hdmi_frl.c bring-up & teardown sequence -> zero traps */
    {
        rdna4_emu_device_t dev;
        CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));
        struct dcn41_hdmi_frl_io io = { &dev, frl_emu_rd_seg, frl_emu_wr_seg, frl_emu_delay_us };

        struct dcn41_frl_tb_input tb_in;
        memset(&tb_in, 0, sizeof(tb_in));
        tb_in.frl_rate_code = 5u; /* FRL5 4x10 Gbps = 40 Gbps */
        tb_in.pixel_clock_khz = 1188000u; /* 3840x2160@120Hz CTA-861 */
        tb_in.h_active = 3840u;
        tb_in.h_blank = 560u;
        tb_in.bpc = 10u;
        tb_in.pixel_encoding = DCN41_FRL_ENC_RGB444;
        tb_in.compressed = 0u;

        struct dcn41_hpo_hdmi_stream_cfg cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.otg = 1u;
        cfg.phy = 1u;
        cfg.bpc = 10u;
        cfg.pixel_encoding = DCN41_FRL_ENC_RGB444;
        cfg.compressed = 0u;
        CHECK(dcn41_hdmi_frl_calc_tb_params(&tb_in, &cfg.tb) == DCN41_FRL_OK);

        /* Bring-up: stream clocks -> PHY FRL enable -> char clocks -> link + LTP training -> stream */
        CHECK(dcn41_hpo_hdmi_enable_stream_clocks(&io, cfg.otg) == DCN41_FRL_OK);
        CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, cfg.phy, true));
        CHECK(dcn41_hpo_hdmi_enable_char_clocks(&io, cfg.phy) == DCN41_FRL_OK);
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u,
                                   DCN41_SEG2_PHY_MUX0_CONTROL + cfg.phy * DCN41_SEG2_PHY_MUX_STRIDE) &
               DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL);
        CHECK(dcn41_hpo_hdmi_link_enable(&io, tb_in.frl_rate_code, true) == DCN41_FRL_OK);
        const uint8_t scdc_ltps[4] = { 5u, 6u, 7u, 8u };
        CHECK(dcn41_hpo_hdmi_link_set_training(&io, tb_in.frl_rate_code, true, scdc_ltps) ==
              DCN41_FRL_OK);
        const uint32_t frl_cfg = rdna4_dcn4_read_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG);
        CHECK(((frl_cfg >> 16) & 0xFu) == 4u && ((frl_cfg >> 20) & 0xFu) == 5u &&
              ((frl_cfg >> 24) & 0xFu) == 6u && ((frl_cfg >> 28) & 0xFu) == 7u);
        CHECK(dcn41_hpo_hdmi_link_set_training(&io, tb_in.frl_rate_code, false, NULL) == DCN41_FRL_OK);
        CHECK(dcn41_hpo_hdmi_stream_configure(&io, &cfg) == DCN41_FRL_OK);
        CHECK(dcn41_hpo_hdmi_stream_enable(&io, &cfg) == DCN41_FRL_OK);
        CHECK(dcn41_hpo_hdmi_stream_set_avmute(&io, false) == DCN41_FRL_OK);
        CHECK(dev.traps.total_recorded == 0u);

        /* Verify active hardware status bits */
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL) &
               DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK) != 0u);
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL) &
               (DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK)) ==
              (DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK));
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) &
               DCN41_HDMI_SE_FIFO_STREAM_ACTIVE_MASK) != 0u);

        /* Reverse teardown: stream -> link -> char clocks -> PHY FRL disable -> stream clocks */
        CHECK(dcn41_hpo_hdmi_stream_disable(&io, cfg.otg) == DCN41_FRL_OK);
        CHECK(dcn41_hpo_hdmi_link_disable(&io) == DCN41_FRL_OK);
        CHECK(dcn41_hpo_hdmi_disable_char_clocks(&io, cfg.phy) == DCN41_FRL_OK);
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u,
                                   DCN41_SEG2_PHY_MUX0_CONTROL + cfg.phy * DCN41_SEG2_PHY_MUX_STRIDE) &
               DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_DIG);
        CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, cfg.phy, false));
        CHECK(dcn41_hpo_hdmi_disable_clocks(&io, cfg.otg, cfg.phy) == DCN41_FRL_OK);
        /* Re-gating HPO_TOP_CLOCK_CONTROL is now safe after full FRL teardown */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HPO_TOP_CLOCK_CONTROL, 0u));
        CHECK(dev.traps.total_recorded == 0u);

        rdna4_emu_destroy(&dev);
    }
}

static void test_dcn4_dsc_odm_and_ogam_invariants(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, NULL));

    /* Power on pipe 1 and DSC0/DSC1 domains (DOMAIN1, DOMAIN16, DOMAIN17) */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x0080u + 1u * 2u, 0x1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x0089u + 0u * 2u, 0x1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x0089u + 1u * 2u, 0x1u));

    /* Configure 2:1 ODM on OTG0 combining pipes 0 and 1, segment width = 1920 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACBu, 1u | (0u << 16) | (1u << 20)));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACEu, 1920u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u, 1u)); /* OTG0 MASTER_EN */
    /* Unblank HUBP0 and HUBP1 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x05F4u + 0u * 0x00DCu, 0u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x05F4u + 1u * 0x00DCu, 0u));

    /* Negative H1: enable DSC0/DSC1 with full-frame PIC_WIDTH=3840 instead of segment 1920 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 0u * 0x5Cu, 1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 0u * 0x5Cu + 0x14u, 3840u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 1u * 0x5Cu, 1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 1u * 0x5Cu + 0x14u, 1920u));
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_DSC_ODM_MISMATCH) == 1u);

    /* Positive H1: fix DSC0 PIC_WIDTH to match OPTC_SEGMENT_WIDTH (1920) */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 0u * 0x5Cu + 0x14u, 1920u));
    CHECK(rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_DSC_ODM_MISMATCH) == 1u);

    /* Negative G1: asymmetric MPCC_OGAM mode/bank across 2:1 ODM partners 0 & 1 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, 0x007Eu + 0u * 0x5Eu, 2u | (1u << 2))); /* pipe0 RAMB */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, 0x007Eu + 1u * 0x5Eu, 2u | (0u << 2))); /* pipe1 RAMA */
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_ODM_OGAM_ASYMMETRY) == 1u);

    /* Positive G1: atomic OTG0_MASTER_LOCK swap of BOTH ODM partners to RAMB */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B89u, 1u)); /* lock OTG0 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, 0x007Eu + 0u * 0x5Eu, 2u | (1u << 2)));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, 0x007Eu + 1u * 0x5Eu, 2u | (1u << 2)));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B89u, 0u)); /* atomic unlock commits both */
    CHECK(dev.dcn.pipes[0].ogam_bank_cur == 1u && dev.dcn.pipes[1].ogam_bank_cur == 1u);
    CHECK(rdna4_dcn4_check_invariants(&dev.dcn));
    rdna4_emu_tick_frame(&dev);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_ODM_OGAM_ASYMMETRY) == 1u);
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_DSC_ODM_MISMATCH), "dsc-odm-mismatch") == 0);
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_ODM_OGAM_ASYMMETRY), "odm-ogam-asymmetry") == 0);

    rdna4_emu_destroy(&dev);
}

static void test_dcn4_hdmi_frl_format_traps_h2_to_h6(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, NULL));
    struct dcn41_hdmi_frl_io io = { &dev, frl_emu_rd_seg, frl_emu_wr_seg, frl_emu_delay_us };

    struct dcn41_frl_tb_input tb_in;
    memset(&tb_in, 0, sizeof(tb_in));
    tb_in.frl_rate_code = 6u; /* FRL6 4x12 = 48 Gbps */
    tb_in.pixel_clock_khz = 1188000u;
    tb_in.h_active = 3840u;
    tb_in.h_blank = 560u;
    tb_in.bpc = 10u;
    tb_in.pixel_encoding = DCN41_FRL_ENC_RGB444;
    tb_in.compressed = 1u;
    tb_in.dsc_bpp_x16 = 128u; /* 8.0 bpp */
    tb_in.dsc_slices_h = 4u;
    tb_in.dsc_slice_width = 960u;

    struct dcn41_hpo_hdmi_stream_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.otg = 1u;
    cfg.phy = 1u;
    cfg.bpc = 10u;
    cfg.pixel_encoding = DCN41_FRL_ENC_RGB444;
    cfg.compressed = 1u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&tb_in, &cfg.tb) == DCN41_FRL_OK);

    CHECK(dcn41_hpo_hdmi_enable_stream_clocks(&io, cfg.otg) == DCN41_FRL_OK);
    CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, cfg.phy, true));
    CHECK(dcn41_hpo_hdmi_enable_char_clocks(&io, cfg.phy) == DCN41_FRL_OK);
    CHECK(dcn41_hpo_hdmi_link_enable(&io, tb_in.frl_rate_code, true) == DCN41_FRL_OK);
    CHECK(dcn41_hpo_hdmi_stream_configure(&io, &cfg) == DCN41_FRL_OK);
    CHECK(dcn41_hpo_hdmi_stream_enable(&io, &cfg) == DCN41_FRL_OK);

    /* Program valid OTG1_V_SYNC_MODE=1 for compressed FRL and valid CVTEM slots 4..9 */
    const uint32_t otg1_vsync = 0x1B3Au + 1u * 0x80u;
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, otg1_vsync, 0x00000100u));
    uint8_t cvtem[DCN41_HPO_HDMI_PACKET_BYTES];
    memset(cvtem, 0x42, sizeof(cvtem));
    for (uint32_t s = 4u; s <= 9u; ++s) {
        CHECK(dcn41_hpo_hdmi_upload_vpg4_packet(&io, s, cvtem, 1u, false, true) == DCN41_FRL_OK);
    }
    CHECK(rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(dev.traps.total_recorded == 0u);

    const uint32_t saved_pf = rdna4_dcn4_read_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT);
    const uint32_t saved_fifo = rdna4_dcn4_read_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0);
    const uint32_t saved_mode = rdna4_dcn4_read_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_TB_ENC_MODE);

    /* H2 negative: DSC_MODE=1 (444) paired with hw_enc=2 (YCbCr420) */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT,
                               (2u << 16) | (1u << 24)));
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    uint32_t fmt_traps = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH);
    CHECK(fmt_traps >= 1u);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT, saved_pf));

    /* H3 negative: FIFO_CTRL0 COMP_FMT=1 with hw_enc=0 (RGB444 compressed requires COMP_FMT=0) */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
                               saved_fifo | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK));
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH) > fmt_traps);
    fmt_traps = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0, saved_fifo));

    /* H4 negative: reserved borrow mode 3 in HDMI_TB_ENC_MODE */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_TB_ENC_MODE, 3u));
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH) > fmt_traps);
    fmt_traps = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, DCN41_SEG3_HDMI_TB_ENC_MODE, saved_mode));

    /* H5 negative: OTG1_V_SYNC_MODE=0 while compressed FRL is active */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, otg1_vsync, 0u));
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH) > fmt_traps);
    fmt_traps = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, otg1_vsync, 0x00000100u));

    /* H6 negative: CVTEM slot 4 with line=0 and slot 8 with EMP=1 */
    CHECK(dcn41_hpo_hdmi_upload_vpg4_packet(&io, 4u, cvtem, 0u, false, true) == DCN41_FRL_OK);
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH) > fmt_traps);
    fmt_traps = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH);
    CHECK(dcn41_hpo_hdmi_upload_vpg4_packet(&io, 4u, cvtem, 1u, false, true) == DCN41_FRL_OK);

    CHECK(dcn41_hpo_hdmi_upload_vpg4_packet(&io, 8u, cvtem, 1u, true, true) == DCN41_FRL_OK);
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH) > fmt_traps);
    fmt_traps = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH);
    CHECK(dcn41_hpo_hdmi_upload_vpg4_packet(&io, 8u, cvtem, 1u, false, true) == DCN41_FRL_OK);

    /* Positive: restored valid compressed FRL state passes cleanly */
    CHECK(rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH) == fmt_traps);
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH),
                 "hdmi-frl-format-mismatch") == 0);

    rdna4_emu_destroy(&dev);
}

static void test_dcn4_mcache_hpo_budget_and_edid_polish(void) {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, NULL));

    /* Power on pipe 1 (ODM partner of pipe 0) and pipe 2 (independent head) */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x0080u + 1u * 2u, 0x1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x0080u + 2u * 2u, 0x1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACBu, 1u | (0u << 16) | (1u << 20)));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u, 1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 2u * 0x80u, 1u));

    /* Unblank + enable DCC on pipes 0, 1, 2 */
    for (uint32_t p = 0u; p < 3u; ++p) {
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x05F4u + p * 0x00DCu, 0u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x0612u + p * 0x00DCu, 0x2u)); /* DCC=1 */
    }
    /* Negative MCACHE collision: pipe 0 and independent pipe 2 share MCACHE ID 0 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x05FBu + 0u * 0x00DCu, 0xFFFFFF10u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x05FBu + 1u * 0x00DCu, 0xFFFFFF10u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x05FBu + 2u * 0x00DCu, 0xFFFFFF20u));
    CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_MCACHE_COLLISION) >= 1u);

    /* Positive: give independent pipe 2 disjoint IDs (2,3); ODM partners 0 & 1 share (0,1) */
    const uint32_t mc_before = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_MCACHE_COLLISION);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x05FBu + 2u * 0x00DCu, 0xFFFFFF32u));
    CHECK(rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_MCACHE_COLLISION) == mc_before);

    /* Negative HPO FRL budget: second port requesting PHY FRL or PHY_MUX=HDMI_FRL traps */
    CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 1u, true));
    CHECK(!rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 2u, true));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_FRL_BUDGET) == 1u);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u,
                               DCN41_SEG2_PHY_MUX0_CONTROL + 1u * DCN41_SEG2_PHY_MUX_STRIDE,
                               DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL));
    CHECK(!rdna4_dcn4_write_seg(&dev.dcn, 2u,
                                DCN41_SEG2_PHY_MUX0_CONTROL + 2u * DCN41_SEG2_PHY_MUX_STRIDE,
                                DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_FRL_BUDGET) == 2u);

    /* Positive HPO FRL handoff: release port 1, then acquire port 2 cleanly */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u,
                               DCN41_SEG2_PHY_MUX0_CONTROL + 1u * DCN41_SEG2_PHY_MUX_STRIDE,
                               DCN41_PHY_MUX_ENC_TYPE_DIG));
    CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 1u, false));
    CHECK(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 2u, true));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u,
                               DCN41_SEG2_PHY_MUX0_CONTROL + 2u * DCN41_SEG2_PHY_MUX_STRIDE,
                               DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HPO_FRL_BUDGET) == 2u);
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_MCACHE_COLLISION), "mcache-collision") == 0);
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_HPO_FRL_BUDGET), "hpo-frl-budget") == 0);

    /* EDID polish: 12 bpc, >255 Hz safe Range Limits clamp, and >4095px DisplayID 2.0 Type VII */
    uint8_t edid_buf[RDNA4_DCN_EDID_MAX_BYTES];
    rdna4_edid_spec_t spec12;
    memset(&spec12, 0, sizeof(spec12));
    spec12.mfg_id = 0x1E6Du;
    spec12.monitor_name = "GARNET-12BPC";
    spec12.width = 7680u;
    spec12.height = 4320u;
    spec12.refresh_hz = 60u;
    spec12.bpc = 12u;
    spec12.total_blocks = 3u;
    spec12.hdr10 = true;
    spec12.dsc_12 = true;
    spec12.max_frl_rate = RDNA4_FRL_4X12;
    const size_t len12 = rdna4_dcn4_generate_edid(&spec12, edid_buf, sizeof(edid_buf));
    CHECK(len12 == 384u);
    CHECK((edid_buf[20] & 0x70u) == 0x40u); /* 12 bpc */
    CHECK(rdna4_dcn4_edid_block_checksum_ok(edid_buf));
    CHECK(rdna4_dcn4_edid_block_checksum_ok(edid_buf + 128u));
    CHECK(rdna4_dcn4_edid_block_checksum_ok(edid_buf + 256u));
    const uint16_t did_w = (uint16_t)edid_buf[256u + 12u] | ((uint16_t)edid_buf[256u + 13u] << 8);
    CHECK((uint32_t)did_w + 1u == 7680u);

    rdna4_edid_spec_t spec360;
    memset(&spec360, 0, sizeof(spec360));
    spec360.mfg_id = 0x06B3u;
    spec360.monitor_name = "GARNET-360HZ";
    spec360.width = 1920u;
    spec360.height = 1080u;
    spec360.refresh_hz = 360u;
    spec360.bpc = 8u;
    spec360.total_blocks = 2u;
    spec360.vrr = true;
    const size_t len360 = rdna4_dcn4_generate_edid(&spec360, edid_buf, sizeof(edid_buf));
    CHECK(len360 == 256u);
    CHECK(edid_buf[72u + 6u] == 255u); /* Safely clamped uint8_t max VRR/refresh */
    CHECK(rdna4_dcn4_edid_block_checksum_ok(edid_buf));
    CHECK(rdna4_dcn4_edid_block_checksum_ok(edid_buf + 128u));

    rdna4_emu_destroy(&dev);
}

/* ---- Test 14: BACO/BAMACO RunPM Precondition & MMIO Traps + DMUB INBOX0 Lock/Unlock ---- */
static void test_baco_bamaco_runpm_traps_and_fams2_inbox0(void) {
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION),
                 "fams2-topology-violation") == 0);
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_BACO_PRECONDITION), "baco-precondition") == 0);
    CHECK(strcmp(rdna4_trap_code_name(RDNA4_TRAP_BACO_MMIO), "baco-mmio") == 0);

    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, NULL));

    /* 1. DMUB INBOX0 HW lock acquire (bit 23) AND release (bit 24) both ACK via SCRATCH17 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x01F4u, 0u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x01D2u, 0x00800001u)); /* acquire */
    CHECK(rdna4_dcn4_read_seg(&dev.dcn, 2u, 0x01F4u) != 0u);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x01F4u, 0u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x01D2u, 0x01000001u)); /* release */
    CHECK(rdna4_dcn4_read_seg(&dev.dcn, 2u, 0x01F4u) != 0u);

    /* 2. BACO/BAMACO precondition trap: lit OTG0 blocks ArmD3(BAMACO) & ENTER_BACO */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u, 1u)); /* OTG0_CONTROL MASTER_EN=1 */
    CHECK(dev.dcn.pipes[0].otg_enabled);
    CHECK(smu_send(&dev, RDNA4_PPSMC_ARM_D3, RDNA4_D3HOT_SEQ_BAMACO, NULL) ==
          RDNA4_SMU_RESP_REJECTED_PREREQ);
    CHECK(!dev.psp_smu.smu.baco_entered);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_PRECONDITION) == 1u);

    /* 3. Disable OTG0, but leave FAMS2 armed -> still rejected & trapped */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u, 0u));
    CHECK(!dev.dcn.pipes[0].otg_enabled);
    CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, true, 0x1u));
    CHECK(smu_send(&dev, RDNA4_PPSMC_ENTER_BACO, RDNA4_D3HOT_SEQ_BACO, NULL) ==
          RDNA4_SMU_RESP_REJECTED_PREREQ);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_PRECONDITION) == 2u);
    CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, false, 0u));

    /* 4. Func 1 GarnetHDAU still in D0 -> rejected & trapped */
    CHECK(dev.vcn_hdau.hdau.pm_state == 0u);
    CHECK(smu_send(&dev, RDNA4_PPSMC_ARM_D3, RDNA4_D3HOT_SEQ_BAMACO, NULL) ==
          RDNA4_SMU_RESP_REJECTED_PREREQ);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_PRECONDITION) == 3u);

    /* 5. Put Func 1 GarnetHDAU in D3hot, but leave SD0 DMA running -> rejected & trapped */
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_CTL, 0x2u, 4u); /* SD0 RUN */
    rdna4_emu_pci_cfg_write(&dev, 1u, RDNA4_HDA_PM_CAP_OFF + 4u, 2u, 0x0003u); /* D3hot */
    CHECK(dev.vcn_hdau.hdau.pm_state == 3u);
    CHECK(smu_send(&dev, RDNA4_PPSMC_ARM_D3, RDNA4_D3HOT_SEQ_BAMACO, NULL) ==
          RDNA4_SMU_RESP_REJECTED_PREREQ);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_PRECONDITION) == 4u);
    rdna4_emu_hdau_bar0_write(&dev, RDNA4_HDA_REG_SD0_CTL, 0x0u, 4u); /* Stop SD0 DMA */

    /* 6. VCN 5.0 powered up -> rejected & trapped */
    CHECK(smu_send(&dev, RDNA4_PPSMC_POWER_UP_VCN, 0u, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(smu_send(&dev, RDNA4_PPSMC_ARM_D3, RDNA4_D3HOT_SEQ_BAMACO, NULL) ==
          RDNA4_SMU_RESP_REJECTED_PREREQ);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_PRECONDITION) == 5u);
    CHECK(smu_send(&dev, RDNA4_PPSMC_POWER_DOWN_VCN, 0u, NULL) == RDNA4_SMU_RESP_OK);

    /* 7. Active MES/UMQ queue -> rejected & trapped */
    CHECK(rdna4_mes_add_queue(&dev.mes, 1u, RDNA4_Q_UMQ, 0u, 0x100u,
                              RDNA4_VRAM_MC_BASE + 0x00200000ULL, 256u));
    CHECK(smu_send(&dev, RDNA4_PPSMC_ARM_D3, RDNA4_D3HOT_SEQ_BAMACO, NULL) ==
          RDNA4_SMU_RESP_REJECTED_PREREQ);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_PRECONDITION) == 6u);
    CHECK(rdna4_mes_remove_queue(&dev.mes, 1u));
    CHECK(dev.psp_smu.smu.baco_reject_count == 6u);

    /* 8. All engines quiesced + HDAU in D3hot: BACO_AUDIO_D3_PME + ArmD3(BAMACO) succeeds */
    CHECK(smu_send(&dev, RDNA4_PPSMC_BACO_AUDIO_D3_PME, 0u, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(dev.psp_smu.smu.audio_d3_pme_armed);
    CHECK(smu_send(&dev, RDNA4_PPSMC_ARM_D3, RDNA4_D3HOT_SEQ_BAMACO, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(dev.psp_smu.smu.baco_entered && dev.psp_smu.smu.d3_armed);
    CHECK(dev.psp_smu.smu.baco_enter_count == 1u);

    /* 9. Non-MP1 BAR5 MMIO, BAR2 doorbell, and BAR0 fail closed / trap while in BAMACO */
    CHECK(rdna4_emu_mmio_read32(&dev, RDNA4_DMU_SEG2_BASE + 0x1B43u) == 0xFFFFFFFFu);
    rdna4_emu_mmio_write32(&dev, RDNA4_DMU_SEG2_BASE + 0x1B43u, 1u);
    CHECK(!rdna4_emu_bar2_write(&dev, 0x100u, 1u));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_MMIO) == 3u);
    uint32_t bar0_tmp = 0u;
    CHECK(!rdna4_emu_bar0_read(&dev, 0u, &bar0_tmp, sizeof(bar0_tmp)));
    CHECK(bar0_tmp == 0xFFFFFFFFu);
    CHECK(!rdna4_emu_bar0_write(&dev, 0u, &bar0_tmp, sizeof(bar0_tmp)));

    /* 10. Clean exit via ArmD3(ULPS), followed by legacy ENTER_BACO / EXIT_BACO cycle */
    CHECK(smu_send(&dev, RDNA4_PPSMC_ARM_D3, RDNA4_D3HOT_SEQ_ULPS, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(!dev.psp_smu.smu.baco_entered && !dev.psp_smu.smu.d3_armed);
    CHECK(dev.psp_smu.smu.baco_exit_count == 1u);
    CHECK(rdna4_emu_bar0_read(&dev, 0u, &bar0_tmp, sizeof(bar0_tmp)));

    CHECK(smu_send(&dev, RDNA4_PPSMC_ENTER_BACO, RDNA4_D3HOT_SEQ_BACO, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(dev.psp_smu.smu.baco_entered && dev.psp_smu.smu.baco_enter_count == 2u);
    CHECK(smu_send(&dev, RDNA4_PPSMC_EXIT_BACO, 0u, NULL) == RDNA4_SMU_RESP_OK);
    CHECK(!dev.psp_smu.smu.baco_entered && dev.psp_smu.smu.baco_exit_count == 2u);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_MMIO) == 3u);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_BACO_PRECONDITION) == 6u);

    rdna4_emu_destroy(&dev);
}

int main(void) {
    printf("Virtual RDNA 4 Core Hardware CI:\n");
    RUN_TEST(test_sku_profiles_rebar_and_rom);
    RUN_TEST(test_psp_smu_fams2_gfxoff_overdrive);
    RUN_TEST(test_gmc_vmid15_dcc_and_strict_iommu);
    RUN_TEST(test_dcn4_hubp_vmid15_fetch_and_revert);
    RUN_TEST(test_mes_rings_hang_and_isolated_reset);
    RUN_TEST(test_vcn5_and_hdau_independent_iommu);
    RUN_TEST(test_s3_d3cold_vram_loss_recovery);
    RUN_TEST(test_dp_aux_transport_and_qemu_wrapper);
    RUN_TEST(test_applevtd_multislot_gart_s3_and_dual_func_dmar);
    RUN_TEST(test_dcn4_hpo_frl_clock_order_traps);
    RUN_TEST(test_dcn4_dsc_odm_and_ogam_invariants);
    RUN_TEST(test_dcn4_hdmi_frl_format_traps_h2_to_h6);
    RUN_TEST(test_dcn4_mcache_hpo_budget_and_edid_polish);
    RUN_TEST(test_baco_bamaco_runpm_traps_and_fams2_inbox0);
    printf("Core CI summary: %u/%u PASSED\n", g_tests_passed, g_tests_run);
    return (g_tests_passed == g_tests_run) ? 0 : 1;
}
