/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_topology_matrix.cpp: 3-Display & 140+ Heterogeneous Topology Matrix CI
 * exercising Garnet's real pure-integer planners (DP 1.4/2.1 UHBR/MST, HDMI 2.0
 * TMDS / 2.1 FRL / DSC 1.2a / 2:1 ODM Dual-DSC, multi-head pipe/CRB/MALL
 * allocation) against the virtual RDNA 4 DCN 4.01 hardware model with full
 * silicon invariant trap enforcement under ASan + UBSan.
 */
#include "rdna4_emu_device.h"

#include "amd/amdgpu_asic.h"
#include "dcn41_det_pure.h"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn41_hdmi_frl.h"
#include "dcn41_hdmi_frl_pure.h"
#include "dcn41_modeset.h"
#include "dcn41_gamma_pure.h"
#include "dcn_hdmi_modeset_pure.h"
#include "dcn_odm_mst_pure.h"
#include "dcn_vrr_pure.h"
#include "edid_modes_pure.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            g_failures++;                                                                \
            return false;                                                                \
        }                                                                                \
    } while (0)

#define CHECK_VOID(cond)                                                                 \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            g_failures++;                                                                \
            return;                                                                      \
        }                                                                                \
    } while (0)

/* ---- MMIO callback bridges for Garnet pure planners & dcn41_hdmi_frl.c ---- */

uint32_t cb_rd_seg2(void *cookie, uint32_t off) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_read_seg(&dev->dcn, 2u, off);
}

bool cb_wr_seg2(void *cookie, uint32_t off, uint32_t val) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_write_seg(&dev->dcn, 2u, off, val);
}

uint32_t cb_rd_seg1(void *cookie, uint32_t off) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_read_seg(&dev->dcn, 1u, off);
}

bool cb_wr_seg1(void *cookie, uint32_t off, uint32_t val) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_write_seg(&dev->dcn, 1u, off, val);
}

uint32_t cb_rd_seg3(void *cookie, uint32_t off) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_read_seg(&dev->dcn, 3u, off);
}

bool cb_wr_seg3(void *cookie, uint32_t off, uint32_t val) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_write_seg(&dev->dcn, 3u, off, val);
}

uint32_t cb_frl_rd_seg(void *cookie, uint32_t seg, uint32_t off) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_read_seg(&dev->dcn, seg, off);
}

bool cb_frl_wr_seg(void *cookie, uint32_t seg, uint32_t off, uint32_t val) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_write_seg(&dev->dcn, seg, off, val);
}

void cb_delay_us(void *cookie, uint32_t us) {
    (void)cookie;
    (void)us;
}

/* ---- Interface & Monitor Profile Catalog ---- */

enum class LinkIf : uint8_t {
    DviSl = 0,
    HdmiTmds,
    HdmiFrl,
    Dp14Sst,
    Dp21Uhbr10,
    Dp21Uhbr13_5,
    Dp21Uhbr20,
    DpMst,
};

struct MonitorProfile {
    const char      *tag;
    uint32_t         width;
    uint32_t         height;
    uint32_t         refreshHz;
    LinkIf           linkIf;
    uint8_t          bpc;          /* 8, 10, 12 */
    bool             hdr10;
    bool             vrr;
    uint8_t          vrrMinHz;
    uint8_t          vrrMaxHz;
    uint32_t         pixFmt;       /* RDNA4_PIXFMT_* */
    bool             tiledDcc;     /* false=linear VMID0, true=SW_64KB_2D + Inline DCC VMID15 */
    bool             dscCap;
    uint8_t          maxFrlCode;   /* 0=TMDS/DP, 1..6=FRL1..FRL6 */
    uint8_t          cableFrlCode; /* 0=same as maxFrlCode, or degraded cable ceiling */
    bool             forceDualDsc;
    bool             forceOdm;
};

/* 30 distinct realistic monitor profiles spanning 17 resolutions (720p..8K, portrait & ultrawide),
 * 11 refresh rates (30..360 Hz), every interface (DVI, HDMI TMDS, HDMI FRL1..6, DP 1.4/2.1 UHBR,
 * DP MST), 8/10/12 bpc, SDR/HDR10, ARGB8888/ARGB2101010/RGBA16F, and linear vs SW_64KB_2D+DCC. */
enum ProfileId : uint32_t {
    P_DVI_720P_60 = 0,
    P_HDMI14_1080P_30,
    P_HDMI14_1080P_60,
    P_DP14_1080P_PORTRAIT_60,
    P_DP14_1080P_360_VRR,
    P_HDMI14_1920x1200_60,
    P_HDMI14_2560x1080_75,
    P_DP14_1440P_60,
    P_DP14_1440P_PORTRAIT_60,
    P_DP14_1440P_165_VRR,
    P_DP14_1440P_240_DSC,
    P_DP14_2560x1600_240_HDR,
    P_HDMI20_UWQHD_100,
    P_DP14_UWQHD_144_VRR,
    P_DP21_3840x1600_144_U10,
    P_HDMI20_4K_50,
    P_HDMI20_4K_60,
    P_DP14_4K_PORTRAIT_60,
    P_HDMI21_4K_120_FRL5_10B,
    P_HDMI21_4K_120_FRL6_12B,
    P_HDMI21_4K_144_FRL6_DSC,
    P_HDMI21_4K_240_FRL6_ODM_DSC,
    P_DP21_4K_240_U20_ODM,
    P_DP14_DQHD_120_DSC,
    P_DP21_5K2K_120_U135_ODM,
    P_DP14_5K_60_DSC,
    P_DP21_6K_60_U135_ODM,
    P_HDMI21_8K_60_FRL6_ODM_DSC,
    P_HDMI21_4K_160_FRL4_DEG,
    P_MST_1080P_60,
    P_MST_1440P_60,
    P_MST_4K_60,
    P_COUNT
};

static const MonitorProfile kProfiles[P_COUNT] = {
    /* tag, W, H, Hz, LinkIf, bpc, hdr10, vrr, vmin, vmax, pixFmt, dcc, dsc, maxFrl, cableFrl, dualDsc, forceOdm */
    { "DVI-720p60",        1280,  720,  60, LinkIf::DviSl,        8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "HDMI-1080p30",      1920, 1080,  30, LinkIf::HdmiTmds,     8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "HDMI-1080p60",      1920, 1080,  60, LinkIf::HdmiTmds,     8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "DP14-1080pPort60",  1080, 1920,  60, LinkIf::Dp14Sst,      8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    true,  false, 0, 0, false, false },
    { "DP14-1080p360VRR",  1920, 1080, 360, LinkIf::Dp14Sst,      8, false, true,  48, 255, RDNA4_PIXFMT_ARGB8888,    true,  true,  0, 0, false, false },
    { "HDMI-WUXGA60",      1920, 1200,  60, LinkIf::HdmiTmds,     8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "HDMI-2560x1080-75", 2560, 1080,  75, LinkIf::HdmiTmds,     8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "DP14-1440p60",      2560, 1440,  60, LinkIf::Dp14Sst,      8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "DP14-1440pPort60",  1440, 2560,  60, LinkIf::Dp14Sst,     10, false, false,  0,   0, RDNA4_PIXFMT_ARGB2101010, true,  false, 0, 0, false, false },
    { "DP14-1440p165VRR",  2560, 1440, 165, LinkIf::Dp14Sst,     10, true,  true,  48, 165, RDNA4_PIXFMT_ARGB2101010, true,  false, 0, 0, false, false },
    { "DP14-1440p240DSC",  2560, 1440, 240, LinkIf::Dp14Sst,     10, true,  true,  48, 240, RDNA4_PIXFMT_RGBA16F,     true,  true,  0, 0, false, false },
    { "DP14-WQXGA240HDR",  2560, 1600, 240, LinkIf::Dp14Sst,     10, true,  true,  48, 240, RDNA4_PIXFMT_RGBA16F,     true,  true,  0, 0, false, false },
    { "HDMI20-UWQHD100",   3440, 1440, 100, LinkIf::HdmiTmds,     8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "DP14-UWQHD144VRR",  3440, 1440, 144, LinkIf::Dp14Sst,     10, true,  true,  48, 144, RDNA4_PIXFMT_ARGB2101010, true,  true,  0, 0, false, false },
    { "DP21-3840x1600U10", 3840, 1600, 144, LinkIf::Dp21Uhbr10,  10, true,  true,  48, 144, RDNA4_PIXFMT_RGBA16F,     true,  true,  0, 0, false, false },
    { "HDMI20-4K50",       3840, 2160,  50, LinkIf::HdmiTmds,     8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "HDMI20-4K60",       3840, 2160,  60, LinkIf::HdmiTmds,     8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "DP14-4KPort60",     2160, 3840,  60, LinkIf::Dp14Sst,     10, false, false,  0,   0, RDNA4_PIXFMT_ARGB2101010, true,  false, 0, 0, false, false },
    { "FRL5-4K120-10b",    3840, 2160, 120, LinkIf::HdmiFrl,     10, true,  true,  48, 120, RDNA4_PIXFMT_ARGB2101010, true,  false, 5, 5, false, false },
    { "FRL6-4K120-12b",    3840, 2160, 120, LinkIf::HdmiFrl,     12, true,  true,  48, 120, RDNA4_PIXFMT_RGBA16F,     true,  false, 6, 6, false, false },
    { "FRL6-4K144-DSC",    3840, 2160, 144, LinkIf::HdmiFrl,     10, true,  true,  48, 144, RDNA4_PIXFMT_RGBA16F,     true,  true,  6, 6, false, false },
    { "FRL6-4K240-ODM",    3840, 2160, 240, LinkIf::HdmiFrl,     10, true,  true,  48, 240, RDNA4_PIXFMT_RGBA16F,     true,  true,  6, 6, true,  true  },
    { "DP21-4K240-U20ODM", 3840, 2160, 240, LinkIf::Dp21Uhbr20,  10, true,  true,  48, 240, RDNA4_PIXFMT_RGBA16F,     true,  true,  0, 0, false, true  },
    { "DP14-DQHD120DSC",   5120, 1440, 120, LinkIf::Dp14Sst,     10, true,  false,  0,   0, RDNA4_PIXFMT_ARGB2101010, true,  true,  0, 0, false, false },
    { "DP21-5K2K120ODM",   5120, 2160, 120, LinkIf::Dp21Uhbr13_5,10, true,  false,  0,   0, RDNA4_PIXFMT_RGBA16F,     true,  true,  0, 0, false, true  },
    { "DP14-5K60DSC",      5120, 2880,  60, LinkIf::Dp14Sst,     10, false, false,  0,   0, RDNA4_PIXFMT_ARGB2101010, true,  true,  0, 0, false, false },
    { "DP21-6K60-U135ODM", 6016, 3384,  60, LinkIf::Dp21Uhbr13_5,10, true,  false,  0,   0, RDNA4_PIXFMT_RGBA16F,     true,  true,  0, 0, false, true  },
    { "FRL6-8K60-ODM",     7680, 4320,  60, LinkIf::HdmiFrl,     10, true,  false,  0,   0, RDNA4_PIXFMT_RGBA16F,     true,  true,  6, 6, true,  true  },
    { "FRL4Deg-4K160DSC",  3840, 2160, 160, LinkIf::HdmiFrl,     10, true,  true,  48, 160, RDNA4_PIXFMT_RGBA16F,     true,  true,  6, 4, false, false },
    { "MST-1080p60",       1920, 1080,  60, LinkIf::DpMst,        8, false, false,  0,   0, RDNA4_PIXFMT_ARGB8888,    false, false, 0, 0, false, false },
    { "MST-1440p60",       2560, 1440,  60, LinkIf::DpMst,       10, false, false,  0,   0, RDNA4_PIXFMT_ARGB2101010, true,  false, 0, 0, false, false },
    { "MST-4K60",          3840, 2160,  60, LinkIf::DpMst,       10, true,  false,  0,   0, RDNA4_PIXFMT_ARGB2101010, true,  true,  0, 0, false, false },
};

bool is_dp_if(LinkIf l) {
    return l == LinkIf::Dp14Sst || l == LinkIf::Dp21Uhbr10 ||
           l == LinkIf::Dp21Uhbr13_5 || l == LinkIf::Dp21Uhbr20 || l == LinkIf::DpMst;
}

rdna4_edid_spec_t make_edid_spec(const MonitorProfile &mp, const rdna4edidmodes::DetailedTiming &t) {
    rdna4_edid_spec_t s {};
    s.mfg_id = 0x1E6Du;
    s.product_code = static_cast<uint16_t>((mp.width ^ mp.height ^ mp.refreshHz) & 0xFFFFu);
    s.serial_number = (mp.width << 12) ^ mp.refreshHz;
    s.monitor_name = mp.tag;
    s.width = mp.width;
    s.height = mp.height;
    s.refresh_hz = mp.refreshHz;
    s.pixel_clock_khz = static_cast<uint32_t>((t.pixelClockHz + 500ULL) / 1000ULL);
    s.hblank = t.hBlank;
    s.vblank = t.vBlank;
    s.bpc = mp.bpc;
    s.total_blocks = (mp.width > 4095u || mp.height > 4095u) ? 4u : 2u;
    s.hdr10 = mp.hdr10;
    s.vrr = mp.vrr;
    s.vrr_min_hz = mp.vrrMinHz;
    s.vrr_max_hz = mp.vrrMaxHz;
    s.dsc_12 = mp.dscCap;
    s.max_frl_rate = static_cast<rdna4_frl_rate_t>(mp.maxFrlCode);
    s.corrupt_mode = RDNA4_EDID_VALID;
    return s;
}

rdna4aux::DpcdCaps make_dpcd_caps(const MonitorProfile &mp) {
    rdna4aux::DpcdCaps d {};
    d.valid = true;
    d.dpcdRev = 0x14u;
    d.maxLinkRate = 0x1Eu; /* HBR3 */
    d.maxLaneCount = 4u;
    d.tps3Supported = true;
    d.enhancedFraming = true;
    d.tps4Supported = true;
    d.curLinkBwSet = 0x1Eu;
    d.curLaneCountSet = 4u;
    d.fecCap = 0x01u;
    d.msaTimingParIgnore = mp.vrr;
    d.adaptiveSyncSdpSupported = mp.vrr;
    d.extCapPresent = 1u;
    d.extMaxLinkRate = 0x1Eu;
    if (mp.dscCap) {
        d.dscSupported = true;
        d.dscRev = 0x21u;          /* DSC 1.2 (major=1 in [3:0], minor=2 in [7:4]) */
        d.dscRcBufBlkSize = 0x01u; /* 4 KiB block */
        d.dscRcBufSize = 0x07u;    /* 32 KiB */
        d.dscSliceCap1 = 0x2Bu;    /* 1, 2, 4, 8 slices */
        d.dscSliceCap2 = 0x00u;
        d.dscLineBufDepth = 0x04u; /* 13 bits */
        d.dscBlockPred = 0x01u;
        d.dscColorFormatCap = 0x01u; /* RGB */
        d.dscColorDepthCap = 0x06u;  /* 8 & 10 bpc */
        d.dscPeakThroughput0 = 0x0Eu;/* 1000 Mpx/s per slice */
        d.dscMaxSliceWidth = 0x10u;  /* 16 * 320 = 5120 px */
        d.dscMinBppInc = 0x00u;      /* 1/16 bpp */
    }
    if (mp.linkIf == LinkIf::Dp21Uhbr10 || mp.linkIf == LinkIf::Dp21Uhbr13_5 ||
        mp.linkIf == LinkIf::Dp21Uhbr20) {
        d.codingCap = 0x03u; /* 8b/10b + 128b/132b */
        d.uhbrValid = true;
        d.uhbrRates = rdna4aux::kUhbrRateBit10;
        if (mp.linkIf == LinkIf::Dp21Uhbr13_5 || mp.linkIf == LinkIf::Dp21Uhbr20) {
            d.uhbrRates |= rdna4aux::kUhbrRateBit13_5;
        }
        if (mp.linkIf == LinkIf::Dp21Uhbr20) {
            d.uhbrRates |= rdna4aux::kUhbrRateBit20;
        }
    }
    return d;
}

rdna4hdmiauto::HdmiSinkCaps make_hdmi_caps(const MonitorProfile &mp) {
    rdna4hdmiauto::HdmiSinkCaps c {};
    c.valid = true;
    if (mp.linkIf == LinkIf::DviSl) {
        c.isHdmi = false;
        c.maxTmdsClockKhz = 165000u;
        return c;
    }
    c.isHdmi = true;
    c.hasHfVsdb = (mp.linkIf == LinkIf::HdmiFrl || mp.width >= 3440u);
    c.scdcPresent = c.hasHfVsdb;
    c.maxTmdsClockKhz = c.hasHfVsdb ? 600000u : 340000u;
    c.maxFrlRateCode = mp.maxFrlCode;
    if (mp.vrr) {
        c.vrrMinHz = mp.vrrMinHz ? mp.vrrMinHz : 48u;
        c.vrrMaxHz = mp.vrrMaxHz ? mp.vrrMaxHz : 120u;
    }
    if (mp.dscCap && mp.linkIf == LinkIf::HdmiFrl) {
        c.dsc12Supported = true;
        c.dsc10bpc = true;
        c.dsc12bpc = true;
        c.dscAllBpp = true;
        c.dscMaxFrlRateCode = mp.maxFrlCode;
        c.dscMaxSlicesCode = 5u; /* 8 slices @ 400 MHz/slice = 3200 MHz */
        c.dscTotalChunkKBytes = 31u; /* 32 KiB */
        c.dscTotalChunkKBytesValid = true;
    }
    return c;
}

rdna4multi::MallProfile query_sku_mall(rdna4_sku_id_t sku) {
    const rdna4_sku_profile_t *sp = rdna4_get_sku_profile(sku);
    const amdgpu::AsicId asic =
        (sp && sp->device_id == 0x7590u) ? amdgpu::AsicId::Navi44 : amdgpu::AsicId::Navi48;
    const uint32_t ch = rdna4multi::fallback_umc_channels(
        asic, sp ? sp->device_id : 0x7550u, sp ? sp->rev_id : 0xC0u);
    return rdna4multi::query_mall_profile(asic, ch);
}

void power_on_pipe(rdna4_emu_device_t *dev, uint32_t pipe) {
    (void)rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x0080u + pipe * 2u, 0x00000001u);
}

void power_on_dsc(rdna4_emu_device_t *dev, uint32_t dsc) {
    (void)rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x0089u + dsc * 2u, 0x00000001u);
}

/* Map a 4 KiB VRAM leaf PTE with GFX12 Inline DCC (bit 58) in 4-level MMHUB VMID 15. */
bool map_dcc_vram(rdna4_emu_device_t *dev, uint32_t ptSlot, uint64_t gpu_va, uint64_t vram_off) {
    const uint64_t pdb2_off = 0x00400000ULL;
    const uint64_t pdb1_off = 0x00401000ULL;
    const uint64_t pdb0_off = 0x00402000ULL;
    const uint64_t ptb_off  = 0x00403000ULL + static_cast<uint64_t>(ptSlot & 0xFu) * 0x1000ULL;

    const uint32_t i_pdb2 = static_cast<uint32_t>((gpu_va >> 39) & 0x1FFu);
    const uint32_t i_pdb1 = static_cast<uint32_t>((gpu_va >> 30) & 0x1FFu);
    const uint32_t i_pdb0 = static_cast<uint32_t>((gpu_va >> 21) & 0x1FFu);
    const uint32_t i_ptb  = static_cast<uint32_t>((gpu_va >> 12) & 0x1FFu);

    const uint64_t pde2 = (RDNA4_VRAM_MC_BASE + pdb1_off) | RDNA4_PTE_VALID;
    const uint64_t pde1 = (RDNA4_VRAM_MC_BASE + pdb0_off) | RDNA4_PTE_VALID;
    const uint64_t pde0 = (RDNA4_VRAM_MC_BASE + ptb_off)  | RDNA4_PTE_VALID;
    const uint64_t leaf = (RDNA4_VRAM_MC_BASE + vram_off) | RDNA4_PTE_VALID |
                          RDNA4_PTE_READABLE | RDNA4_PTE_DCC_GFX12 | RDNA4_PTE_IS_PTE;

    CHECK(rdna4_vram_write(&dev->pci, pdb2_off + static_cast<uint64_t>(i_pdb2) * 8u, &pde2, 8u));
    CHECK(rdna4_vram_write(&dev->pci, pdb1_off + static_cast<uint64_t>(i_pdb1) * 8u, &pde1, 8u));
    CHECK(rdna4_vram_write(&dev->pci, pdb0_off + static_cast<uint64_t>(i_pdb0) * 8u, &pde0, 8u));
    CHECK(rdna4_vram_write(&dev->pci, ptb_off  + static_cast<uint64_t>(i_ptb)  * 8u, &leaf, 8u));

    const uint64_t root_mc = RDNA4_VRAM_MC_BASE + pdb2_off;
    rdna4_emu_mmio_write32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_LO + 15u * 2u,
                           static_cast<uint32_t>(root_mc));
    rdna4_emu_mmio_write32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_PT_BASE_HI + 15u * 2u,
                           static_cast<uint32_t>(root_mc >> 32));
    rdna4_emu_mmio_write32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_CTX0_CNTL + 15u, 7u);
    rdna4_emu_mmio_write32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_INV_ENG0_REQ, (1u << 15));
    return (rdna4_emu_mmio_read32(dev, RDNA4_MMHUB_BASE + RDNA4_MMHUB_INV_ENG0_ACK) & (1u << 15)) != 0u;
}

/* Program one HUBP+CNVC+MPCC_OGAM pipe cleanly (with disjoint MCACHE IDs per head). */
bool program_pipe_surface(rdna4_emu_device_t *dev, uint32_t pipe, uint32_t headIdx,
                          uint32_t pitchPx, uint32_t pixFmt, bool tiledDcc,
                          uint64_t fbBase, uint64_t vramOff) {
    const uint32_t hBase = 0x05E0u + pipe * 0x00DCu;
    const uint32_t cBase = 0x0CCFu + pipe * 0x016Bu;

    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x05F4u - 0x05E0u), 0u)); /* Unblank */
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x0607u - 0x05E0u),
                               (pitchPx > 0u ? pitchPx - 1u : 1919u)));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x05E7u - 0x05E0u),
                               tiledDcc ? 3u /* SW_64KB_2D */ : 0u));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x0612u - 0x05E0u),
                               tiledDcc ? 2u /* DCC=1 */ : 0u));
    if (tiledDcc) {
        /* Disjoint MCACHE ID pair per independent head: head h uses IDs (2*h, 2*h+1).
         * 2:1 ODM sibling pipes share the same headIdx and thus legitimately share IDs. */
        const uint32_t id0 = (headIdx * 2u) & 0xFu;
        const uint32_t id1 = (headIdx * 2u + 1u) & 0xFu;
        const uint32_t mcacheCfg = 0xFFFFFF00u | (id1 << 4) | id0;
        CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x05FBu - 0x05E0u), mcacheCfg));
        CHECK(map_dcc_vram(dev, headIdx, fbBase, vramOff));
        CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x0609u - 0x05E0u), 15u));
    } else {
        CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x05FBu - 0x05E0u), 0xFFFFFFFFu));
        CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x0609u - 0x05E0u), 0u));
    }
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x060Au - 0x05E0u),
                               static_cast<uint32_t>(fbBase & 0xFFFFFFFFULL)));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, hBase + (0x060Bu - 0x05E0u),
                               static_cast<uint32_t>(fbBase >> 32)));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, cBase, pixFmt));
    return true;
}

/* Atomically upload HDR10 PQ LUT into inactive OGAM bank and swap under OTG_MASTER_UPDATE_LOCK. */
bool commit_ogam_hdr10(rdna4_emu_device_t *dev, uint32_t otg, uint32_t p0,
                       bool odm2to1, uint32_t p1, uint32_t targetBank) {
    const uint32_t lockReg = 0x1B89u + otg * 0x80u;
    const uint32_t pipes[2] = { p0, p1 };
    const uint32_t n = odm2to1 ? 2u : 1u;

    /* 1. Upload LUT samples into the INACTIVE target bank while OTG is still scanning old bank. */
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t ob = DCN41_MPCC_OGAM0_BASE_OFF + pipes[i] * DCN41_MPCC_OGAM_STRIDE;
        const uint32_t hostSel = (targetBank & 1u) << 6;
        CHECK(rdna4_dcn4_write_seg(&dev->dcn, 3u, ob + DCN41_MPCC_OGAM_REL_LUT_CONTROL, hostSel | 0x07u));
        CHECK(rdna4_dcn4_write_seg(&dev->dcn, 3u, ob + DCN41_MPCC_OGAM_REL_LUT_INDEX, 0u));
        CHECK(rdna4_dcn4_write_seg(&dev->dcn, 3u, ob + DCN41_MPCC_OGAM_REL_LUT_DATA, 0x18000u + targetBank));
    }

    /* 2. Lock OTG, switch both ODM partners (or single pipe) to targetBank, unlock atomically. */
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, lockReg, 1u));
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t ob = DCN41_MPCC_OGAM0_BASE_OFF + pipes[i] * DCN41_MPCC_OGAM_STRIDE;
        CHECK(rdna4_dcn4_write_seg(&dev->dcn, 3u, ob + DCN41_MPCC_OGAM_REL_CONTROL,
                                   2u | ((targetBank & 1u) << 2)));
    }
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, lockReg, 0u));
    return true;
}

/* Full end-to-end execution of a 1..3-display heterogeneous topology combination. */
struct ComboHeadSpec {
    ProfileId profile;
    uint32_t  port;    /* Physical connector/DIG 0..3 (MST heads share parent DP DIG) */
    uint8_t   mstVcpi; /* 0 for SST/HDMI/DVI, 1..3 for DP MST downstream sinks */
};

struct ComboResult {
    bool ok { false };
    uint32_t totalPipesUsed { 0u };
    uint32_t odmHeads { 0u };
    uint32_t dscHeads { 0u };
    uint32_t frlHeads { 0u };
    uint32_t mstHeads { 0u };
};

ComboResult execute_topology_combo(const char *category,
                                   rdna4_sku_id_t sku,
                                   const ComboHeadSpec *heads,
                                   uint32_t headCount,
                                   std::set<std::string> &dedupKeys) {
    ComboResult res {};
    if (!heads || headCount == 0u || headCount > 3u) return res;

    /* Build canonical deduplication key and assert uniqueness */
    std::string key = std::string(category) + "|sku=" + std::to_string(static_cast<int>(sku));
    for (uint32_t i = 0u; i < headCount; ++i) {
        key += "|h" + std::to_string(i) + ":" + kProfiles[heads[i].profile].tag +
               "@p" + std::to_string(heads[i].port) +
               (heads[i].mstVcpi ? ("v" + std::to_string(heads[i].mstVcpi)) : "");
    }
    if (!dedupKeys.insert(key).second) {
        fprintf(stderr, "  [FAIL] Duplicate combination key detected: %s\n", key.c_str());
        g_failures++;
        return res;
    }

    rdna4_emu_device_t dev;
    if (!rdna4_emu_init(&dev, sku, nullptr)) {
        g_failures++;
        return res;
    }

    const auto mall = query_sku_mall(sku);
    if (!mall.valid) {
        fprintf(stderr, "  [FAIL] Invalid MALL profile for combo %s\n", key.c_str());
        g_failures++;
        rdna4_emu_destroy(&dev);
        return res;
    }

    rdna4multi::DisplayRequest reqs[rdna4multi::kMaxDisplays] {};
    rdna4edidmodes::DetailedTiming timings[3] {};
    rdna4hdmi::HdmiModePlan hdmiPlans[3] {};
    rdna4modeset::ModePlan dpPlans[3] {};
    bool headUsesFrl[3] {};
    bool headUsesDsc[3] {};
    uint8_t headDscSlices[3] {};
    uint16_t headDscBppX16[3] {};
    bool headDualDsc[3] {};
    uint8_t headFrlRate[3] {};
    uint32_t mstParentAttachedMask = 0u;
    rdna4atom::FrlEncoderBudget frlBudget {};
    bool primaryIsFrl = false;
    uint8_t primaryFrlDig = 0xFFu;

    /* 1. Generate EDIDs, attach sinks, train links, and run real Garnet planners per head */
    for (uint32_t i = 0u; i < headCount; ++i) {
        const MonitorProfile &mp = kProfiles[heads[i].profile];
        const uint32_t port = heads[i].port;
        timings[i] = rdna4edidmodes::makeCvtRb2Timing(mp.width, mp.height, mp.refreshHz);
        const uint32_t pclkKhz = static_cast<uint32_t>((timings[i].pixelClockHz + 500ULL) / 1000ULL);
        const rdna4_edid_spec_t espec = make_edid_spec(mp, timings[i]);

        /* Verify parametric EDID generator & checksums */
        uint8_t edidCheck[RDNA4_DCN_EDID_MAX_BYTES] {};
        const size_t elen = rdna4_dcn4_generate_edid(&espec, edidCheck, sizeof(edidCheck));
        if (elen < 256u || (elen % 128u) != 0u) {
            fprintf(stderr, "  [FAIL] EDID generation failed for %s\n", key.c_str());
            g_failures++;
            rdna4_emu_destroy(&dev);
            return res;
        }
        for (size_t b = 0u; b < elen; b += 128u) {
            if (!rdna4_dcn4_edid_block_checksum_ok(edidCheck + b)) {
                fprintf(stderr, "  [FAIL] EDID checksum failed for %s\n", key.c_str());
                g_failures++;
                rdna4_emu_destroy(&dev);
                return res;
            }
        }

        if (mp.linkIf == LinkIf::DpMst) {
            if ((mstParentAttachedMask & (1u << port)) == 0u) {
                if (!rdna4_dcn4_attach_sink(&dev.dcn, port, RDNA4_PORT_DP_MST, &espec, RDNA4_FRL_NONE)) {
                    g_failures++;
                    rdna4_emu_destroy(&dev);
                    return res;
                }
                rdna4_dcn4_set_link_trained(&dev.dcn, port, true, 0x1Eu, 4u);
                mstParentAttachedMask |= (1u << port);
            }
            const uint32_t sinkIdx = (heads[i].mstVcpi > 0u) ? (heads[i].mstVcpi - 1u) : 0u;
            if (!rdna4_dcn4_attach_mst_sink(&dev.dcn, port, sinkIdx, &espec, 1200u) ||
                !rdna4_dcn4_mst_allocate_vcpi(&dev.dcn, port, sinkIdx, heads[i].mstVcpi, 16u)) {
                fprintf(stderr, "  [FAIL] MST VCPI alloc failed for %s\n", key.c_str());
                g_failures++;
                rdna4_emu_destroy(&dev);
                return res;
            }
            const auto dpcd = make_dpcd_caps(mp);
            dpPlans[i] = rdna4modeset::planMode(timings[i], dpcd, 1650000u, 1600000u,
                                                true, mp.dscCap, mp.bpc, 10u, true, false);
            if (dpPlans[i].tier == rdna4modeset::LinkTier::Unsupported) {
                fprintf(stderr, "  [FAIL] DP MST planMode failed for %s\n", key.c_str());
                g_failures++;
                rdna4_emu_destroy(&dev);
                return res;
            }
            headUsesDsc[i] = dpPlans[i].useDsc;
            headDscSlices[i] = static_cast<uint8_t>(dpPlans[i].dscSlicesH);
            headDscBppX16[i] = static_cast<uint16_t>(dpPlans[i].dscBppX16);
            res.mstHeads++;
        } else if (is_dp_if(mp.linkIf)) {
            if (!rdna4_dcn4_attach_sink(&dev.dcn, port, RDNA4_PORT_DP_SST, &espec, RDNA4_FRL_NONE)) {
                g_failures++;
                rdna4_emu_destroy(&dev);
                return res;
            }
            const auto dpcd = make_dpcd_caps(mp);
            dpPlans[i] = rdna4modeset::planMode(timings[i], dpcd, 1650000u, 1600000u,
                                                true, mp.dscCap, mp.bpc, 10u, true, true);
            if (dpPlans[i].tier == rdna4modeset::LinkTier::Unsupported) {
                fprintf(stderr, "  [FAIL] DP planMode failed for %s (%s)\n", key.c_str(), mp.tag);
                g_failures++;
                rdna4_emu_destroy(&dev);
                return res;
            }
            rdna4_dcn4_set_link_trained(&dev.dcn, port, true, dpPlans[i].targetLinkRate, dpPlans[i].targetLanes);
            headUsesDsc[i] = dpPlans[i].useDsc;
            headDscSlices[i] = static_cast<uint8_t>(dpPlans[i].dscSlicesH);
            headDscBppX16[i] = static_cast<uint16_t>(dpPlans[i].dscBppX16);
        } else {
            /* HDMI TMDS / HDMI FRL / DVI */
            const rdna4_frl_rate_t cableCap =
                static_cast<rdna4_frl_rate_t>(mp.cableFrlCode ? mp.cableFrlCode : mp.maxFrlCode);
            const rdna4_port_kind_t pkind =
                (mp.linkIf == LinkIf::HdmiFrl) ? RDNA4_PORT_HDMI_FRL : RDNA4_PORT_HDMI_TMDS;
            if (!rdna4_dcn4_attach_sink(&dev.dcn, port, pkind, &espec, cableCap)) {
                g_failures++;
                rdna4_emu_destroy(&dev);
                return res;
            }
            const auto hcaps = make_hdmi_caps(mp);
            rdna4hdmiauto::ScdcProbe scdc {};
            scdc.attempted = (mp.linkIf != LinkIf::DviSl);
            scdc.readable = hcaps.scdcPresent;
            scdc.sinkVersion = hcaps.scdcPresent ? 1u : 0u;

            bool allowFrlHere = (mp.linkIf == LinkIf::HdmiFrl);
            if (allowFrlHere) {
                if (!primaryIsFrl) {
                    (void)frlBudget.try_acquire(static_cast<uint8_t>(port));
                    primaryIsFrl = true;
                    primaryFrlDig = static_cast<uint8_t>(port);
                } else {
                    allowFrlHere = rdna4hdmiauto::allow_secondary_hdmi_frl(
                        frlBudget, true, primaryFrlDig, static_cast<uint8_t>(port), true);
                }
            }

            hdmiPlans[i] = rdna4hdmi::plan_hdmi_mode(
                timings[i], hcaps, scdc, mp.bpc, mp.hdr10, allowFrlHere,
                /*dscBppX16=*/0u, /*allowDualDsc=*/true, /*singlePipeMaxClkKhz=*/1600000u);
            if (hdmiPlans[i].status != rdna4hdmi::HdmiPlanStatus::Ok) {
                fprintf(stderr, "  [FAIL] plan_hdmi_mode failed (%u) for %s (%s)\n",
                        static_cast<unsigned>(hdmiPlans[i].status), key.c_str(), mp.tag);
                g_failures++;
                rdna4_emu_destroy(&dev);
                return res;
            }

            /* Exercise degraded-cable FRL step-down via real plan_hdmi_frl_fallback_mode */
            if (hdmiPlans[i].transport == rdna4hdmi::HdmiTransport::HdmiFrl) {
                rdna4_frl_rate_t achieved = RDNA4_FRL_NONE;
                const auto reqFrl = static_cast<rdna4_frl_rate_t>(rdna4hdmi::frl_rate_code(hdmiPlans[i].frlRate));
                if (!rdna4_dcn4_hdmi_train_frl(&dev.dcn, port, reqFrl, &achieved)) {
                    g_failures++;
                    rdna4_emu_destroy(&dev);
                    return res;
                }
                if (static_cast<uint8_t>(achieved) < rdna4hdmi::frl_rate_code(hdmiPlans[i].frlRate)) {
                    auto cappedCaps = hcaps;
                    cappedCaps.maxFrlRateCode = static_cast<uint8_t>(achieved);
                    if (cappedCaps.dscMaxFrlRateCode > cappedCaps.maxFrlRateCode) {
                        cappedCaps.dscMaxFrlRateCode = cappedCaps.maxFrlRateCode;
                    }
                    const auto fb = rdna4hdmi::plan_hdmi_frl_fallback_mode(
                        timings[i], cappedCaps, scdc, hdmiPlans[i], mp.hdr10,
                        achieved != RDNA4_FRL_NONE, mp.dscCap, true, 1600000u);
                    if (fb.status != rdna4hdmi::HdmiPlanStatus::Ok) {
                        fprintf(stderr, "  [FAIL] FRL fallback failed for %s\n", key.c_str());
                        g_failures++;
                        rdna4_emu_destroy(&dev);
                        return res;
                    }
                    hdmiPlans[i] = fb;
                }
            } else {
                const uint8_t scdc20 = hdmiPlans[i].scrambling ? 0x03u : 0x00u;
                (void)rdna4_dcn4_scdc_write(&dev.dcn, port, 0x20u, scdc20);
                rdna4_dcn4_set_link_trained(&dev.dcn, port, true, 0u, 0u);
            }

            if (hdmiPlans[i].transport == rdna4hdmi::HdmiTransport::HdmiFrl) {
                headUsesFrl[i] = true;
                headFrlRate[i] = rdna4hdmi::frl_rate_code(hdmiPlans[i].frlRate);
                headUsesDsc[i] = hdmiPlans[i].useDsc;
                headDscSlices[i] = hdmiPlans[i].dscSlicesH;
                headDscBppX16[i] = hdmiPlans[i].dscBppX16;
                headDualDsc[i] = hdmiPlans[i].dscDualEngine;
                res.frlHeads++;
            }
        }

        /* Populate DisplayRequest for Garnet's real multi-head pipe allocator */
        reqs[i].active = true;
        reqs[i].displayId = i + 1u;
        reqs[i].dig = port;
        reqs[i].hpd = port;
        reqs[i].pinnedPrimary = (i == 0u);
        reqs[i].preferredOtg = (i == 0u) ? 0u : rdna4multi::kPipeNone;
        reqs[i].isDp = is_dp_if(mp.linkIf);
        reqs[i].isMst = (mp.linkIf == LinkIf::DpMst);
        reqs[i].mstVcpi = heads[i].mstVcpi;
        reqs[i].width = mp.width;
        reqs[i].height = mp.height;
        reqs[i].hTotal = static_cast<uint32_t>(timings[i].hTotal());
        reqs[i].vTotal = static_cast<uint32_t>(timings[i].vTotal());
        reqs[i].pixelClockKhz = pclkKhz;
        reqs[i].bpc = mp.bpc;
        reqs[i].dscEnabled = headUsesDsc[i];
        reqs[i].dscSlicesH = headDscSlices[i];
        reqs[i].dscBppX16 = headDscBppX16[i];
        reqs[i].forceOdm2to1 = mp.forceOdm || headDualDsc[i] || dpPlans[i].useOdmCombine;
    }

    /* 2. Run Garnet's real 4-pipe / 2:1 ODM / MST / CRB / MALL allocator */
    rdna4multi::AllocatorConfig acfg {};
    acfg.maxDispClkKhz = 1650000u;
    acfg.maxDppClkKhz = 1600000u;
    acfg.allowOdmCombine = true;
    acfg.allowMst = true;
    acfg.compbufSegs = 4u;
    acfg.mall = mall;

    const auto mplan = rdna4multi::allocate_pipes(reqs, headCount, acfg);
    if (mplan.status != rdna4multi::AllocStatus::Ok) {
        fprintf(stderr, "  [FAIL] allocate_pipes failed (%s) for %s\n",
                rdna4multi::alloc_status_name(mplan.status), key.c_str());
        g_failures++;
        rdna4_emu_destroy(&dev);
        return res;
    }
    res.totalPipesUsed = mplan.totalPipesUsed;

    /* 3. Program CRB/DET budget via real shrink-before-grow rdna4det::program_multi_pipe_det */
    rdna4det::Hw detHw {};
    detHw.cookie = &dev;
    detHw.rdSeg2 = cb_rd_seg2;
    detHw.wrSeg2 = cb_wr_seg2;
    detHw.rdSeg1 = cb_rd_seg1;
    detHw.wrSeg1 = cb_wr_seg1;
    detHw.rdSeg3 = cb_rd_seg3;
    detHw.wrSeg3 = cb_wr_seg3;
    detHw.delayUs = cb_delay_us;
    if (rdna4det::program_multi_pipe_det(detHw, mplan.crbPlan) != rdna4det::kOk) {
        fprintf(stderr, "  [FAIL] program_multi_pipe_det failed for %s\n", key.c_str());
        g_failures++;
        rdna4_emu_destroy(&dev);
        return res;
    }

    /* 4. Program all active heads on the virtual DCN 4.01 silicon */
    struct dcn41_hdmi_frl_io frlIo = { &dev, cb_frl_rd_seg, cb_frl_wr_seg, cb_delay_us };

    for (uint32_t i = 0u; i < headCount; ++i) {
        const MonitorProfile &mp = kProfiles[heads[i].profile];
        const auto &ht = mplan.heads[i];
        const uint32_t otg = ht.otg;
        const uint32_t p0 = ht.hubp;
        const bool odm = ht.odmCombine;
        const uint32_t p1 = ht.partnerPipe;
        if (odm) res.odmHeads++;
        if (headUsesDsc[i]) res.dscHeads++;

        power_on_pipe(&dev, p0);
        if (odm) power_on_pipe(&dev, p1);
        if (headUsesDsc[i]) {
            power_on_dsc(&dev, p0);
            if (odm) power_on_dsc(&dev, p1);
        }

        /* Program ODM / OPTC segment routing and width */
        if (odm) {
            const auto odmRegs = rdna4multi::compute_odm_combine_regs(
                otg, p0, p1, mp.width, mp.height, /*enableCombine=*/true);
            (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACBu + otg * 0x10u, odmRegs.optcDataSourceSelect);
            (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACEu + otg * 0x10u, ht.segmentWidth);
            (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Eu + otg * 0x80u, odmRegs.otgHTimingCntl);
        } else {
            (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACBu + otg * 0x10u, (p0 << 16));
            (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACEu + otg * 0x10u, mp.width);
            (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Eu + otg * 0x80u, 0u);
        }

        /* Program DSC top + PPS PIC_WIDTH matching OPTC_SEGMENT_WIDTH (verified by H1) */
        if (headUsesDsc[i]) {
            const uint32_t picW = odm ? ht.segmentWidth : mp.width;
            (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + p0 * 0x5Cu, 1u);
            (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + p0 * 0x5Cu + 0x14u, picW);
            if (odm) {
                (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + p1 * 0x5Cu, 1u);
                (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + p1 * 0x5Cu + 0x14u, picW);
            }
        }

        /* Program HUBP + CNVC + disjoint FB + disjoint MCACHE IDs (shared across ODM partners) */
        const uint64_t vramOff = 0x04000000ULL + static_cast<uint64_t>(i) * 0x08000000ULL;
        const uint64_t fbBase = mp.tiledDcc ? (0x0000100000000000ULL + vramOff)
                                            : (RDNA4_VRAM_MC_BASE + vramOff);
        const uint32_t pitchPx = ((mp.width + 63u) & ~63u);
        if (!program_pipe_surface(&dev, p0, i, pitchPx, mp.pixFmt, mp.tiledDcc, fbBase, vramOff)) {
            rdna4_emu_destroy(&dev);
            return res;
        }
        if (odm) {
            if (!program_pipe_surface(&dev, p1, i, pitchPx, mp.pixFmt, mp.tiledDcc, fbBase, vramOff)) {
                rdna4_emu_destroy(&dev);
                return res;
            }
        }

        /* Program OTG timing, VRR bounds (with FAMS2 disarmed), and OTG_V_SYNC_MODE (H5) */
        const uint32_t otgOff = otg * 0x80u;
        (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Fu + otgOff,
                                   static_cast<uint32_t>(timings[i].vTotal()) - 1u);
        if (mp.vrr) {
            rdna4vrr::VrrCaps vc {};
            vc.supported = true;
            vc.vMinHz = mp.vrrMinHz ? mp.vrrMinHz : 48u;
            vc.vMaxHz = mp.refreshHz;
            const auto vb = rdna4vrr::computeVrrTimingBounds(timings[i], vc);
            if (vb.valid) {
                (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B30u + otgOff, vb.vTotalMin - 1u);
                (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B31u + otgOff, vb.vTotalMax - 1u);
                (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B33u + otgOff, 0x3u);
            }
        }
        const bool frlComp = headUsesFrl[i] && headUsesDsc[i];
        (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B3Au + otgOff, frlComp ? 0x00000100u : 0u);
        (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + otgOff, 1u); /* OTG MASTER_EN */

        /* HDR10 atomic MPCC_OGAM commit (both ODM partners when 2:1 ODM) */
        if (mp.hdr10) {
            if (!commit_ogam_hdr10(&dev, otg, p0, odm, p1, 0u)) {
                rdna4_emu_destroy(&dev);
                return res;
            }
        }

        /* Enable transport stream */
        if (headUsesFrl[i]) {
            struct dcn41_hpo_hdmi_stream_cfg scfg {};
            scfg.otg = otg;
            scfg.phy = heads[i].port;
            scfg.bpc = hdmiPlans[i].bpc;
            scfg.pixel_encoding = DCN41_FRL_ENC_RGB444;
            scfg.compressed = headUsesDsc[i] ? 1u : 0u;
            scfg.tb = hdmiPlans[i].tbParams;

            if (dcn41_hpo_hdmi_enable_stream_clocks(&frlIo, scfg.otg) != DCN41_FRL_OK ||
                !rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, scfg.phy, true) ||
                dcn41_hpo_hdmi_enable_char_clocks(&frlIo, scfg.phy) != DCN41_FRL_OK ||
                dcn41_hpo_hdmi_link_enable(&frlIo, headFrlRate[i], true) != DCN41_FRL_OK ||
                dcn41_hpo_hdmi_stream_configure(&frlIo, &scfg) != DCN41_FRL_OK ||
                dcn41_hpo_hdmi_stream_enable(&frlIo, &scfg) != DCN41_FRL_OK) {
                fprintf(stderr, "  [FAIL] HPO HDMI FRL programming failed for %s\n", key.c_str());
                g_failures++;
                rdna4_emu_destroy(&dev);
                return res;
            }
            if (headUsesDsc[i]) {
                /* Pack & upload real 6-packet CVTEM EMP set into VPG4 slots 4..9 (line=1, emp=0) */
                uint8_t pps[128] {};
                rdna4modeset::DscParams ppsParams {};
                const uint32_t slH = rdna4modeset::chooseDscSliceHeight(mp.height);
                (void)rdna4modeset::computeDscParams(mp.width, mp.height, headDscSlices[i], slH,
                                                     13u, &ppsParams, true, 2u,
                                                     hdmiPlans[i].bpc, headDscBppX16[i]);
                rdna4modeset::packDscPps128(ppsParams, pps);
                uint8_t cvtem[rdna4hdmifrl::kCvtemPacketCount][rdna4hdmifrl::kCvtemPacketBytes] {};
                const uint16_t hBack = static_cast<uint16_t>(
                    timings[i].hBlank > (timings[i].hSyncOffset + timings[i].hSyncWidth)
                        ? (timings[i].hBlank - timings[i].hSyncOffset - timings[i].hSyncWidth)
                        : 16u);
                rdna4hdmifrl::pack_hdmi_dsc_cvtem_emp(
                    pps, static_cast<uint16_t>(timings[i].hSyncOffset),
                    static_cast<uint16_t>(timings[i].hSyncWidth), hBack,
                    static_cast<uint16_t>(scfg.tb.hc_active_target * 3u), cvtem, true);
                for (uint32_t s = 0u; s < rdna4hdmifrl::kCvtemPacketCount; ++s) {
                    if (dcn41_hpo_hdmi_upload_vpg4_packet(
                            &frlIo, rdna4hdmifrl::kCvtemVpg4BaseSlot + s,
                            cvtem[s], 1u, false, true) != DCN41_FRL_OK) {
                        fprintf(stderr, "  [FAIL] CVTEM VPG4 upload failed for %s\n", key.c_str());
                        g_failures++;
                        rdna4_emu_destroy(&dev);
                        return res;
                    }
                }
            }
            (void)dcn41_hpo_hdmi_stream_set_avmute(&frlIo, false);
        } else {
            const uint32_t dig = heads[i].port;
            if (is_dp_if(mp.linkIf)) {
                (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u + dig * 0x124u, 1u);
            } else {
                (void)rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x20BDu + dig * 0x124u, 1u);
            }
        }
    }

    /* 5. Tick 3 full display frames and enforce ALL silicon invariant traps */
    for (uint32_t f = 0u; f < 3u; ++f) {
        rdna4_emu_tick_frame(&dev);
    }
    const bool invOk = rdna4_dcn4_check_invariants(&dev.dcn);
    if (!invOk || dev.traps.total_recorded != 0u) {
        fprintf(stderr, "  [FAIL] Invariant trap(s)=%u in combo %s\n",
                dev.traps.total_recorded, key.c_str());
        for (uint32_t ti = 0u; ti < dev.traps.count; ++ti) {
            fprintf(stderr, "    trap[%u] %s (%s): %s\n", ti,
                    rdna4_trap_code_name(dev.traps.entries[ti].code),
                    dev.traps.entries[ti].origin, dev.traps.entries[ti].message);
        }
        g_failures++;
        rdna4_emu_destroy(&dev);
        return res;
    }

    rdna4_emu_destroy(&dev);
    res.ok = true;
    return res;
}

/* ---- Category 1: Single-Display Sweep (29 distinct combinations) ---- */
uint32_t run_cat1_single_display(std::set<std::string> &keys) {
    uint32_t count = 0u;
    for (uint32_t pid = 0u; pid < P_MST_1080P_60; ++pid) {
        const auto p = static_cast<ProfileId>(pid);
        const rdna4_sku_id_t sku = (pid & 1u) ? RDNA4_SKU_NAVI48_16G_FULL_BAR
                                              : RDNA4_SKU_NAVI44_FULL_BAR;
        const uint32_t port = is_dp_if(kProfiles[p].linkIf) ? 0u : 1u;
        const ComboHeadSpec hs[1] = { { p, port, 0u } };
        const auto r = execute_topology_combo("cat1-single", sku, hs, 1u, keys);
        if (r.ok) count++;
    }
    return count;
}

/* ---- Category 2: Dual-Display Heterogeneous Pairs (42 distinct combinations) ---- */
uint32_t run_cat2_dual_display(std::set<std::string> &keys) {
    struct DualCase {
        rdna4_sku_id_t sku;
        ProfileId      a;
        uint32_t       portA;
        uint8_t        vcpiA;
        ProfileId      b;
        uint32_t       portB;
        uint8_t        vcpiB;
    };
    static const DualCase kDualCases[] = {
        /* Navi 44 (1xDP + 2xHDMI) heterogeneous pairs */
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1440P_60,           0, 0, P_HDMI14_1080P_60,        1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1440P_165_VRR,      0, 0, P_HDMI14_1080P_30,        1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_2560x1600_240_HDR,  0, 0, P_HDMI20_4K_60,           1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_2560x1600_240_HDR,  0, 0, P_HDMI21_4K_120_FRL5_10B, 1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_2560x1600_240_HDR,  0, 0, P_HDMI21_4K_144_FRL6_DSC, 1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1080P_360_VRR,      0, 0, P_HDMI20_UWQHD_100,       1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_UWQHD_144_VRR,      0, 0, P_HDMI20_4K_50,           1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_DQHD_120_DSC,       0, 0, P_HDMI14_1920x1200_60,    1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_5K_60_DSC,          0, 0, P_HDMI14_2560x1080_75,    1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1080P_PORTRAIT_60,  0, 0, P_HDMI21_4K_120_FRL6_12B, 1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1440P_PORTRAIT_60,  0, 0, P_HDMI21_4K_160_FRL4_DEG, 1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_4K_PORTRAIT_60,     0, 0, P_DVI_720P_60,            1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_3840x1600_144_U10,  0, 0, P_HDMI20_4K_60,           1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_4K_240_U20_ODM,     0, 0, P_HDMI14_1080P_60,        1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_5K2K_120_U135_ODM,  0, 0, P_HDMI20_4K_60,           1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_6K_60_U135_ODM,     0, 0, P_HDMI21_4K_120_FRL5_10B, 1, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_4K_240_FRL6_ODM_DSC, 1, 0, P_DP14_1440P_60,       0, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_8K_60_FRL6_ODM_DSC,  1, 0, P_HDMI14_1080P_60,     2, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_4K_120_FRL5_10B,  1, 0, P_HDMI20_4K_60,           2, 0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_4K_144_FRL6_DSC,  1, 0, P_DVI_720P_60,            2, 0 },
        { RDNA4_SKU_NAVI44_SMALL_BAR, P_DP14_1440P_240_DSC,     0, 0, P_HDMI20_4K_60,           1, 0 },
        /* Navi 48 (2xDP + 2xHDMI, 16G & 32G) heterogeneous pairs */
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_2560x1600_240_HDR,  0, 0, P_DP14_4K_PORTRAIT_60,    1, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_4K_240_U20_ODM,     0, 0, P_DP14_1440P_165_VRR,     1, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_6K_60_U135_ODM,     0, 0, P_DP14_5K_60_DSC,         1, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_5K2K_120_U135_ODM,  0, 0, P_DP14_1080P_360_VRR,     1, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_3840x1600_144_U10,  0, 0, P_HDMI21_4K_120_FRL6_12B, 2, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_DQHD_120_DSC,       0, 0, P_HDMI21_4K_144_FRL6_DSC, 2, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_5K_60_DSC,          0, 0, P_HDMI21_4K_240_FRL6_ODM_DSC, 2, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_1440P_240_DSC,      0, 0, P_HDMI21_8K_60_FRL6_ODM_DSC,  2, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_UWQHD_144_VRR,      0, 0, P_HDMI21_4K_160_FRL4_DEG, 2, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_1080P_360_VRR,      0, 0, P_HDMI21_4K_120_FRL5_10B, 2, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_HDMI20_4K_60,            2, 0, P_HDMI20_UWQHD_100,       3, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_HDMI21_4K_120_FRL6_12B,  2, 0, P_HDMI20_4K_50,           3, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_HDMI21_4K_144_FRL6_DSC,  2, 0, P_HDMI14_1920x1200_60,    3, 0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_HDMI21_4K_240_FRL6_ODM_DSC, 2, 0, P_HDMI14_2560x1080_75, 3, 0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_DP21_6K_60_U135_ODM,     0, 0, P_HDMI20_4K_60,           2, 0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_HDMI21_8K_60_FRL6_ODM_DSC, 2, 0, P_DP14_1440P_PORTRAIT_60, 0, 0 },
        /* DP MST 2-sink daisy-chain pairs sharing one parent DP DIG */
        { RDNA4_SKU_NAVI44_FULL_BAR,     P_MST_1080P_60, 0, 1, P_MST_1440P_60, 0, 2 },
        { RDNA4_SKU_NAVI44_FULL_BAR,     P_MST_1440P_60, 0, 1, P_MST_4K_60,    0, 2 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_MST_1080P_60, 0, 1, P_MST_4K_60,    0, 2 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_MST_4K_60,    1, 1, P_MST_1440P_60, 1, 2 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_4K_240_U20_ODM, 0, 0, P_HDMI21_4K_120_FRL5_10B, 2, 0 },
    };

    uint32_t count = 0u;
    for (const auto &c : kDualCases) {
        const ComboHeadSpec hs[2] = {
            { c.a, c.portA, c.vcpiA },
            { c.b, c.portB, c.vcpiB },
        };
        const auto r = execute_topology_combo("cat2-dual", c.sku, hs, 2u, keys);
        if (r.ok) count++;
    }
    return count;
}

/* ---- Category 3: Triple-Display 3-Pipe (1+1+1) Heterogeneous Triples (48 distinct combos) ---- */
uint32_t run_cat3_triple_3pipe(std::set<std::string> &keys) {
    struct TripleCase {
        rdna4_sku_id_t sku;
        ProfileId a; uint32_t pA; uint8_t vA;
        ProfileId b; uint32_t pB; uint8_t vB;
        ProfileId c; uint32_t pC; uint8_t vC;
    };
    static const TripleCase kTriple3Pipe[] = {
        /* Navi 44: 1xDP + 2xHDMI triples (ports 0=DP, 1=HDMI, 2=HDMI) */
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1440P_60,          0,0, P_HDMI14_1080P_60,        1,0, P_HDMI14_1080P_30,     2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1440P_165_VRR,     0,0, P_HDMI20_4K_60,           1,0, P_HDMI14_1080P_60,     2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1440P_240_DSC,     0,0, P_HDMI21_4K_120_FRL5_10B, 1,0, P_HDMI14_1920x1200_60, 2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_2560x1600_240_HDR, 0,0, P_HDMI21_4K_120_FRL6_12B, 1,0, P_HDMI20_4K_60,        2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_2560x1600_240_HDR, 0,0, P_HDMI21_4K_144_FRL6_DSC, 1,0, P_HDMI14_2560x1080_75, 2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_2560x1600_240_HDR, 0,0, P_HDMI21_4K_160_FRL4_DEG, 1,0, P_DVI_720P_60,         2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1080P_360_VRR,     0,0, P_HDMI20_UWQHD_100,       1,0, P_HDMI20_4K_50,        2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1080P_PORTRAIT_60, 0,0, P_HDMI21_4K_120_FRL5_10B, 1,0, P_HDMI20_4K_60,        2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_1440P_PORTRAIT_60, 0,0, P_HDMI20_4K_60,           1,0, P_HDMI14_1080P_60,     2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_4K_PORTRAIT_60,    0,0, P_HDMI21_4K_144_FRL6_DSC, 1,0, P_HDMI14_1080P_30,     2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_UWQHD_144_VRR,     0,0, P_HDMI20_4K_50,           1,0, P_DVI_720P_60,         2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_3840x1600_144_U10, 0,0, P_HDMI21_4K_120_FRL5_10B, 1,0, P_HDMI14_1920x1200_60, 2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_DQHD_120_DSC,      0,0, P_HDMI20_4K_60,           1,0, P_HDMI14_1080P_60,     2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP14_5K_60_DSC,         0,0, P_HDMI21_4K_120_FRL6_12B, 1,0, P_HDMI14_2560x1080_75, 2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_4K_120_FRL5_10B, 1,0, P_DP14_1440P_165_VRR,     0,0, P_HDMI20_UWQHD_100,    2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_4K_144_FRL6_DSC, 1,0, P_DP14_1080P_360_VRR,     0,0, P_HDMI14_1080P_60,     2,0 },
        { RDNA4_SKU_NAVI44_SMALL_BAR, P_DP14_1440P_165_VRR,    0,0, P_HDMI20_4K_60,           1,0, P_HDMI14_1080P_60,     2,0 },
        { RDNA4_SKU_NAVI44_SMALL_BAR, P_DP14_5K_60_DSC,        0,0, P_HDMI21_4K_120_FRL5_10B, 1,0, P_DVI_720P_60,         2,0 },
        /* Navi 48: 2xDP + 1xHDMI triples (ports 0=DP, 1=DP, 2=HDMI) */
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_2560x1600_240_HDR, 0,0, P_DP14_1440P_165_VRR,     1,0, P_HDMI20_4K_60,           2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_2560x1600_240_HDR, 0,0, P_DP14_4K_PORTRAIT_60,    1,0, P_HDMI21_4K_120_FRL5_10B, 2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_1080P_360_VRR,     0,0, P_DP14_1440P_240_DSC,     1,0, P_HDMI21_4K_120_FRL6_12B, 2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_3840x1600_144_U10, 0,0, P_DP14_1080P_PORTRAIT_60, 1,0, P_HDMI21_4K_144_FRL6_DSC, 2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_DQHD_120_DSC,      0,0, P_DP14_1440P_PORTRAIT_60, 1,0, P_HDMI21_4K_160_FRL4_DEG, 2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_5K_60_DSC,         0,0, P_DP14_UWQHD_144_VRR,     1,0, P_HDMI20_4K_50,           2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_5K_60_DSC,         0,0, P_DP14_1440P_60,          1,0, P_HDMI14_1920x1200_60,    2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_UWQHD_144_VRR,     0,0, P_DP14_1080P_360_VRR,     1,0, P_HDMI14_2560x1080_75,    2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_1440P_240_DSC,     0,0, P_DP21_3840x1600_144_U10, 1,0, P_DVI_720P_60,            2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_4K_PORTRAIT_60,    0,0, P_DP14_1080P_PORTRAIT_60, 1,0, P_HDMI20_UWQHD_100,       2,0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_DP14_5K_60_DSC,         0,0, P_DP14_DQHD_120_DSC,      1,0, P_HDMI21_4K_144_FRL6_DSC, 2,0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_DP21_3840x1600_144_U10, 0,0, P_DP14_2560x1600_240_HDR, 1,0, P_HDMI21_4K_120_FRL6_12B, 2,0 },
        /* Navi 48: 1xDP + 2xHDMI triples (ports 0=DP, 2=HDMI, 3=HDMI) */
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_2560x1600_240_HDR, 0,0, P_HDMI21_4K_120_FRL5_10B, 2,0, P_HDMI20_4K_60,           3,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_5K_60_DSC,         0,0, P_HDMI21_4K_144_FRL6_DSC, 2,0, P_HDMI20_UWQHD_100,       3,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP14_1080P_360_VRR,     0,0, P_HDMI21_4K_120_FRL6_12B, 2,0, P_HDMI14_1080P_60,        3,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_3840x1600_144_U10, 0,0, P_HDMI21_4K_160_FRL4_DEG, 2,0, P_HDMI20_4K_50,           3,0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_DP14_DQHD_120_DSC,      0,0, P_HDMI21_4K_120_FRL5_10B, 2,0, P_HDMI14_1920x1200_60,    3,0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_HDMI21_4K_144_FRL6_DSC, 2,0, P_DP14_4K_PORTRAIT_60,    0,0, P_HDMI14_1080P_30,        3,0 },
        /* DP MST 2-sink + HDMI triples */
        { RDNA4_SKU_NAVI44_FULL_BAR,     P_MST_1080P_60, 0,1, P_MST_1440P_60, 0,2, P_HDMI20_4K_60,           1,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR,     P_MST_1440P_60, 0,1, P_MST_4K_60,    0,2, P_HDMI14_1080P_60,        1,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR,     P_MST_1080P_60, 0,1, P_MST_4K_60,    0,2, P_HDMI21_4K_120_FRL5_10B, 1,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR,     P_MST_1440P_60, 0,1, P_MST_4K_60,    0,2, P_HDMI21_4K_144_FRL6_DSC, 1,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_MST_1080P_60, 0,1, P_MST_1440P_60, 0,2, P_HDMI21_4K_120_FRL6_12B, 2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_MST_1440P_60, 0,1, P_MST_4K_60,    0,2, P_HDMI20_UWQHD_100,       2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_MST_1080P_60, 0,1, P_MST_4K_60,    0,2, P_DP14_1440P_165_VRR,     1,0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_MST_1440P_60, 0,1, P_MST_4K_60,    0,2, P_DP14_2560x1600_240_HDR, 1,0 },
        /* DP MST 3-sink daisy-chain on ONE parent DP DIG (3 distinct VCPIs) */
        { RDNA4_SKU_NAVI44_FULL_BAR,     P_MST_1080P_60, 0,1, P_MST_1440P_60, 0,2, P_MST_4K_60,    0,3 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_MST_1080P_60, 0,1, P_MST_1440P_60, 0,2, P_MST_4K_60,    0,3 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_MST_1080P_60, 1,1, P_MST_1440P_60, 1,2, P_MST_4K_60,    1,3 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_MST_1440P_60, 0,1, P_MST_1080P_60, 0,2, P_DVI_720P_60,  2,0 },
    };

    uint32_t count = 0u;
    for (const auto &c : kTriple3Pipe) {
        const ComboHeadSpec hs[3] = {
            { c.a, c.pA, c.vA },
            { c.b, c.pB, c.vB },
            { c.c, c.pC, c.vC },
        };
        const auto r = execute_topology_combo("cat3-triple3p", c.sku, hs, 3u, keys);
        if (r.ok && r.totalPipesUsed == 3u) {
            count++;
        } else if (r.ok) {
            fprintf(stderr, "  [FAIL] Expected 3 pipes in cat3, got %u\n", r.totalPipesUsed);
            g_failures++;
        }
    }
    return count;
}

/* ---- Category 4: Triple-Display 4-Pipe Saturated (2:1 ODM + 1 + 1) Matrix (22 distinct combos) ---- */
uint32_t run_cat4_triple_4pipe_odm(std::set<std::string> &keys) {
    struct OdmTripleCase {
        rdna4_sku_id_t sku;
        ProfileId a; uint32_t pA; uint8_t vA;
        ProfileId b; uint32_t pB; uint8_t vB;
        ProfileId c; uint32_t pC; uint8_t vC;
    };
    static const OdmTripleCase kOdmTriples[] = {
        /* DP 2.1 2:1 ODM (4K240 / 5K2K120 / 6K60) + 2 independent secondaries = 4/4 pipes saturated */
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_4K_240_U20_ODM,    0,0, P_HDMI20_4K_60,           1,0, P_HDMI14_1080P_60,        2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_4K_240_U20_ODM,    0,0, P_HDMI21_4K_120_FRL5_10B, 1,0, P_HDMI14_1080P_30,        2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_4K_240_U20_ODM,    0,0, P_HDMI21_4K_144_FRL6_DSC, 1,0, P_DVI_720P_60,            2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_5K2K_120_U135_ODM, 0,0, P_HDMI20_4K_60,           1,0, P_HDMI14_1920x1200_60,    2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_5K2K_120_U135_ODM, 0,0, P_HDMI21_4K_120_FRL6_12B, 1,0, P_HDMI14_2560x1080_75,    2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_6K_60_U135_ODM,    0,0, P_HDMI20_UWQHD_100,       1,0, P_HDMI14_1080P_60,        2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_DP21_6K_60_U135_ODM,    0,0, P_HDMI21_4K_160_FRL4_DEG, 1,0, P_HDMI20_4K_50,           2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_4K_240_U20_ODM,    0,0, P_DP14_1440P_165_VRR,     1,0, P_HDMI20_4K_60,           2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_4K_240_U20_ODM,    0,0, P_DP14_4K_PORTRAIT_60,    1,0, P_HDMI21_4K_120_FRL5_10B, 2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_5K2K_120_U135_ODM, 0,0, P_DP14_1080P_360_VRR,     1,0, P_HDMI21_4K_144_FRL6_DSC, 2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_6K_60_U135_ODM,    0,0, P_DP14_5K_60_DSC,         1,0, P_HDMI20_4K_60,           2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_6K_60_U135_ODM,    0,0, P_DP14_1440P_PORTRAIT_60, 1,0, P_HDMI21_4K_120_FRL6_12B, 2,0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_DP21_6K_60_U135_ODM,    0,0, P_DP14_2560x1600_240_HDR, 1,0, P_HDMI21_4K_144_FRL6_DSC, 2,0 },
        /* HDMI 2.1 FRL 2:1 ODM Dual-DSC (4K240 & 8K60) + 2 secondaries = 4/4 pipes saturated */
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_4K_240_FRL6_ODM_DSC, 1,0, P_DP14_1440P_165_VRR,     0,0, P_HDMI14_1080P_60,        2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_4K_240_FRL6_ODM_DSC, 1,0, P_DP14_5K_60_DSC,         0,0, P_HDMI20_4K_60,           2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_8K_60_FRL6_ODM_DSC,  1,0, P_DP14_1440P_60,          0,0, P_HDMI14_1080P_30,        2,0 },
        { RDNA4_SKU_NAVI44_FULL_BAR, P_HDMI21_8K_60_FRL6_ODM_DSC,  1,0, P_DP14_1080P_PORTRAIT_60, 0,0, P_DVI_720P_60,            2,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_HDMI21_4K_240_FRL6_ODM_DSC, 2,0, P_DP14_2560x1600_240_HDR, 0,0, P_DP14_1440P_PORTRAIT_60, 1,0 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_HDMI21_8K_60_FRL6_ODM_DSC,  2,0, P_DP14_UWQHD_144_VRR,     0,0, P_DP14_1080P_360_VRR,     1,0 },
        { RDNA4_SKU_NAVI48_32G_FULL_BAR, P_HDMI21_8K_60_FRL6_ODM_DSC,  2,0, P_DP14_DQHD_120_DSC,      0,0, P_HDMI20_4K_60,           3,0 },
        /* 2:1 ODM + DP MST 2-sink on secondary port = 4/4 pipes saturated */
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_DP21_4K_240_U20_ODM,        0,0, P_MST_1080P_60, 1,1, P_MST_1440P_60, 1,2 },
        { RDNA4_SKU_NAVI48_16G_FULL_BAR, P_HDMI21_4K_240_FRL6_ODM_DSC, 2,0, P_MST_1440P_60, 0,1, P_MST_4K_60,    0,2 },
    };

    uint32_t count = 0u;
    for (const auto &c : kOdmTriples) {
        const ComboHeadSpec hs[3] = {
            { c.a, c.pA, c.vA },
            { c.b, c.pB, c.vB },
            { c.c, c.pC, c.vC },
        };
        const auto r = execute_topology_combo("cat4-triple4p-odm", c.sku, hs, 3u, keys);
        if (r.ok && r.totalPipesUsed == 4u && r.odmHeads == 1u) {
            count++;
        } else if (r.ok) {
            fprintf(stderr, "  [FAIL] Expected 4 pipes + 1 ODM head in cat4, got pipes=%u odm=%u\n",
                    r.totalPipesUsed, r.odmHeads);
            g_failures++;
        }
    }
    return count;
}

/* ---- Category 5: Triple-Display Fail-Closed & Arbitration Matrix (16 distinct combos) ---- */
uint32_t run_cat5_fail_closed_and_arbitration(std::set<std::string> &keys) {
    uint32_t count = 0u;
    auto record = [&](const char *name) {
        const std::string k = std::string("cat5-arb|") + name;
        if (!keys.insert(k).second) {
            fprintf(stderr, "  [FAIL] Duplicate cat5 key: %s\n", k.c_str());
            g_failures++;
            return;
        }
        count++;
    };

    const auto mall48 = query_sku_mall(RDNA4_SKU_NAVI48_16G_FULL_BAR);
    const auto mall44 = query_sku_mall(RDNA4_SKU_NAVI44_FULL_BAR);
    const auto mallGre = rdna4multi::query_mall_profile(
        amdgpu::AsicId::Navi48, rdna4multi::fallback_umc_channels(amdgpu::AsicId::Navi48, 0x7550u, 0xC2u));
    if (!mall48.valid || mall48.physicalMallMiB != 64u ||
        !mall44.valid || mall44.physicalMallMiB != 32u ||
        !mallGre.valid || mallGre.physicalMallMiB != 48u) {
        fprintf(stderr, "  [FAIL] MALL profile mismatch across Navi 44/48 SKUs\n");
        g_failures++;
        return count;
    }

    auto makeReq = [](uint32_t id, uint32_t dig, uint32_t w, uint32_t h, uint32_t pclkKhz,
                      bool isDp, bool isMst, bool forceOdm, bool dsc, uint8_t slices) {
        rdna4multi::DisplayRequest r {};
        r.active = true;
        r.displayId = id;
        r.dig = dig;
        r.hpd = dig;
        r.isDp = isDp;
        r.isMst = isMst;
        r.width = w;
        r.height = h;
        r.pixelClockKhz = pclkKhz;
        r.bpc = 10u;
        r.forceOdm2to1 = forceOdm;
        r.dscEnabled = dsc;
        r.dscSlicesH = slices;
        return r;
    };

    rdna4multi::AllocatorConfig baseCfg {};
    baseCfg.maxDispClkKhz = 1600000u;
    baseCfg.maxDppClkKhz = 1150000u;
    baseCfg.allowOdmCombine = true;
    baseCfg.allowMst = true;
    baseCfg.compbufSegs = 4u;
    baseCfg.mall = mall48;

    /* 1. 5-pipe oversubscription: two 2:1 ODM heads + 3rd head = 5 pipes > 4 */
    {
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 0, 6016, 3384, 1300000, true,  false, true,  true,  8),
            makeReq(2, 1, 7680, 4320, 2100000, false, false, true,  true,  8),
            makeReq(3, 2, 1920, 1080,  148500, false, false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 3u, baseCfg);
        if (pl.status == rdna4multi::AllocStatus::InsufficientPipes) record("5pipe-two-odm-plus-3rd");
        else { fprintf(stderr, "  [FAIL] cat5 #1 status=%s\n", rdna4multi::alloc_status_name(pl.status)); g_failures++; }
    }

    /* 2. 4 displays with one 2:1 ODM = 5 pipes > 4 */
    {
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 0, 6016, 3384, 1300000, true,  false, true,  true,  8),
            makeReq(2, 1, 2560, 1440,  241500, true,  false, false, false, 0),
            makeReq(3, 2, 1920, 1080,  148500, false, false, false, false, 0),
            makeReq(4, 3, 1280,  720,   74250, false, false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 4u, baseCfg);
        if (pl.status == rdna4multi::AllocStatus::InsufficientPipes) record("5pipe-4head-one-odm");
        else { fprintf(stderr, "  [FAIL] cat5 #2 status=%s\n", rdna4multi::alloc_status_name(pl.status)); g_failures++; }
    }

    /* 3. Dual simultaneous HDMI 2.1 FRL arbitration: single HPO_HDMI0 denies 2nd FRL -> steps down to TMDS */
    {
        rdna4atom::FrlEncoderBudget budget {};
        const bool firstOk = budget.try_acquire(1u);
        const bool secondAllowed = rdna4hdmiauto::allow_secondary_hdmi_frl(budget, true, 1u, 2u, true);
        const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
        const auto hcaps = make_hdmi_caps(kProfiles[P_HDMI21_4K_120_FRL5_10B]);
        rdna4hdmiauto::ScdcProbe scdc {};
        scdc.attempted = true; scdc.readable = true; scdc.sinkVersion = 1u;
        const auto secPlan = rdna4hdmi::plan_hdmi_mode(t4k60, hcaps, scdc, 8u, false, secondAllowed);
        if (firstOk && !secondAllowed &&
            secPlan.status == rdna4hdmi::HdmiPlanStatus::Ok &&
            secPlan.transport == rdna4hdmi::HdmiTransport::HdmiTmds) {
            record("single-hpo-frl-arb-stepdown-tmds");
        } else {
            g_failures++;
        }
    }

    /* 4. Dual simultaneous HDMI FRL where 2nd sink asks for 4K120 10bpc -> denied (FrlDisabled) */
    {
        rdna4atom::FrlEncoderBudget budget {};
        (void)budget.try_acquire(1u);
        const bool secondAllowed = rdna4hdmiauto::allow_secondary_hdmi_frl(budget, true, 1u, 2u, true);
        const auto t4k120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u);
        const auto hcaps = make_hdmi_caps(kProfiles[P_HDMI21_4K_120_FRL5_10B]);
        rdna4hdmiauto::ScdcProbe scdc {};
        scdc.attempted = true; scdc.readable = true; scdc.sinkVersion = 1u;
        const auto secPlan = rdna4hdmi::plan_hdmi_mode(t4k120, hcaps, scdc, 10u, true, secondAllowed);
        if (!secondAllowed && secPlan.status == rdna4hdmi::HdmiPlanStatus::FrlDisabled) {
            record("single-hpo-frl-arb-reject-4k120");
        } else {
            g_failures++;
        }
    }

    /* 5. ODM required (6K60 > 5120px) with allowOdmCombine=false -> OdmRequiredButDisabled */
    {
        auto cfg = baseCfg;
        cfg.allowOdmCombine = false;
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 0, 6016, 3384, 1300000, true,  false, false, true,  8),
            makeReq(2, 1, 1920, 1080,  148500, false, false, false, false, 0),
            makeReq(3, 2, 1920, 1080,  148500, false, false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 3u, cfg);
        if (pl.status == rdna4multi::AllocStatus::OdmRequiredButDisabled) record("odm-disabled-6k60");
        else g_failures++;
    }

    /* 6. ODM required by clock (4K240 > 1150 MHz single DPP) with allowOdmCombine=false */
    {
        auto cfg = baseCfg;
        cfg.allowOdmCombine = false;
        const auto t = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 240u);
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 0, 3840, 2160, static_cast<uint32_t>(t.pixelClockHz / 1000ULL), true, false, false, true, 4),
            makeReq(2, 1, 1920, 1080, 148500, false, false, false, false, 0),
            makeReq(3, 2, 1920, 1080, 148500, false, false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 3u, cfg);
        if (pl.status == rdna4multi::AllocStatus::OdmRequiredButDisabled) record("odm-disabled-4k240-clk");
        else g_failures++;
    }

    /* 7. MST requested with allowMst=false -> MstRequiredButDisabled */
    {
        auto cfg = baseCfg;
        cfg.allowMst = false;
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 0, 1920, 1080, 148500, true, true,  false, false, 0),
            makeReq(2, 0, 2560, 1440, 241500, true, true,  false, false, 0),
            makeReq(3, 1, 1920, 1080, 148500, false,false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 3u, cfg);
        if (pl.status == rdna4multi::AllocStatus::MstRequiredButDisabled) record("mst-disabled-triple");
        else g_failures++;
    }

    /* 8. CRB budget exceeded: compbuf=12 + 4 pipes * 3 = 24 > 21 */
    {
        auto cfg = baseCfg;
        cfg.compbufSegs = 12u;
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 0, 3840, 2160, 2100000, true,  false, true,  true,  8),
            makeReq(2, 1, 2560, 1440,  241500, true,  false, false, false, 0),
            makeReq(3, 2, 1920, 1080,  148500, false, false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 3u, cfg);
        if (pl.status == rdna4multi::AllocStatus::CrbBudgetExceeded) record("crb-budget-exceeded-4pipe");
        else g_failures++;
    }

    /* 9. Clock ceiling exceeded: low maxDispClkKhz rejects 8K60 even with 2:1 ODM */
    {
        auto cfg = baseCfg;
        cfg.maxDispClkKhz = 800000u;
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 0, 7680, 4320, 2100000, false, false, true,  true,  8),
            makeReq(2, 1, 1920, 1080,  148500, true,  false, false, false, 0),
            makeReq(3, 2, 1920, 1080,  148500, false, false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 3u, cfg);
        if (pl.status == rdna4multi::AllocStatus::ClockExceeded) record("clock-exceeded-8k60");
        else g_failures++;
    }

    /* 10. DSC slice misalignment on 2:1 ODM (odd slice count 3 on 2:1 ODM) */
    {
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 0, 3840, 2160, 1500000, true,  false, true,  true,  3),
            makeReq(2, 1, 1920, 1080,  148500, false, false, false, false, 0),
            makeReq(3, 2, 1920, 1080,  148500, false, false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 3u, baseCfg);
        if (pl.status == rdna4multi::AllocStatus::DscSliceMisaligned) record("dsc-slice-misaligned-odm");
        else g_failures++;
    }

    /* 11. DIG conflict: two SST displays pinned to the same DIG */
    {
        rdna4multi::DisplayRequest reqs[4] = {
            makeReq(1, 1, 2560, 1440, 241500, true,  false, false, false, 0),
            makeReq(2, 1, 1920, 1080, 148500, false, false, false, false, 0),
            makeReq(3, 2, 1920, 1080, 148500, false, false, false, false, 0),
        };
        const auto pl = rdna4multi::allocate_pipes(reqs, 3u, baseCfg);
        if (pl.status == rdna4multi::AllocStatus::DigConflict) record("dig-conflict-sst-triple");
        else g_failures++;
    }

    /* 12. Degraded HDMI cable (48G sink on 24G FRL3 cable) -> plan_hdmi_frl_fallback_mode switches to DSC */
    {
        const auto t4k120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u);
        auto hcaps = make_hdmi_caps(kProfiles[P_HDMI21_4K_144_FRL6_DSC]);
        rdna4hdmiauto::ScdcProbe scdc {};
        scdc.attempted = true; scdc.readable = true; scdc.sinkVersion = 1u;
        const auto orig = rdna4hdmi::plan_hdmi_mode(t4k120, hcaps, scdc, 10u, true, true);
        hcaps.maxFrlRateCode = 3u; /* Degraded 24 Gbps cable */
        hcaps.dscMaxFrlRateCode = 3u;
        const auto fb = rdna4hdmi::plan_hdmi_frl_fallback_mode(
            t4k120, hcaps, scdc, orig, true, true, true, false, 1150000u);
        if (orig.status == rdna4hdmi::HdmiPlanStatus::Ok && !orig.useDsc &&
            fb.status == rdna4hdmi::HdmiPlanStatus::Ok && fb.useDsc &&
            rdna4hdmi::frl_rate_code(fb.frlRate) <= 3u) {
            record("degraded-cable-frl-to-dsc-fallback");
        } else {
            fprintf(stderr, "  [FAIL] cat5 case 12 orig(st=%u,dsc=%u) fb(st=%u,dsc=%u,frl=%u)\n",
                    static_cast<unsigned>(orig.status), orig.useDsc ? 1u : 0u,
                    static_cast<unsigned>(fb.status), fb.useDsc ? 1u : 0u,
                    rdna4hdmi::frl_rate_code(fb.frlRate));
            g_failures++;
        }
    }

    /* 13. Degraded HDMI cable all the way to TMDS (4K60 on FRL-broken cable) */
    {
        const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
        auto hcaps = make_hdmi_caps(kProfiles[P_HDMI21_4K_120_FRL5_10B]);
        rdna4hdmiauto::ScdcProbe scdc {};
        scdc.attempted = true; scdc.readable = true; scdc.sinkVersion = 1u;
        rdna4hdmi::HdmiModePlan failed {};
        failed.status = rdna4hdmi::HdmiPlanStatus::Ok;
        failed.transport = rdna4hdmi::HdmiTransport::HdmiFrl;
        failed.frlRate = rdna4hdmi::FrlRate::R3x3;
        failed.bpc = 10u;
        hcaps.maxFrlRateCode = 0u;
        const auto fb = rdna4hdmi::plan_hdmi_frl_fallback_mode(
            t4k60, hcaps, scdc, failed, false, false, false, false, 1500000u);
        if (fb.status == rdna4hdmi::HdmiPlanStatus::Ok &&
            fb.transport == rdna4hdmi::HdmiTransport::HdmiTmds && fb.bpc == 8u) {
            record("degraded-cable-frl-to-tmds-fallback");
        } else {
            fprintf(stderr, "  [FAIL] cat5 case 13 fb(st=%u,tr=%u,bpc=%u)\n",
                    static_cast<unsigned>(fb.status), static_cast<unsigned>(fb.transport), fb.bpc);
            g_failures++;
        }
    }

    /* 14. Missing SCDC for >340 MHz HDMI 2.0 TMDS -> ScdcRequiredMissing */
    {
        const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
        const auto hcaps = make_hdmi_caps(kProfiles[P_HDMI20_4K_60]);
        rdna4hdmiauto::ScdcProbe scdc {};
        scdc.attempted = true; scdc.readable = false;
        const auto pl = rdna4hdmi::plan_hdmi_mode(t4k60, hcaps, scdc, 8u, false, false);
        if (pl.status == rdna4hdmi::HdmiPlanStatus::ScdcRequiredMissing) {
            record("hdmi-tmds-missing-scdc-failclosed");
        } else {
            g_failures++;
        }
    }

    /* 15. DVI single-link >165 MHz rejected fail-closed */
    {
        const auto t1440 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u);
        const auto dviCaps = make_hdmi_caps(kProfiles[P_DVI_720P_60]);
        rdna4hdmiauto::ScdcProbe scdc {};
        const auto pl = rdna4hdmi::plan_hdmi_mode(t1440, dviCaps, scdc, 8u, false, true);
        if (pl.status == rdna4hdmi::HdmiPlanStatus::FrlNotSupportedBySink &&
            pl.transport == rdna4hdmi::HdmiTransport::None) {
            record("dvi-sl-exceeds-165mhz-failclosed");
        } else {
            fprintf(stderr, "  [FAIL] cat5 #15 status=%u\n", static_cast<unsigned>(pl.status));
            g_failures++;
        }
    }

    /* 16. Unknown PCI SKU fails closed on UMC channels & MALL profile */
    {
        const uint32_t badCh = rdna4multi::fallback_umc_channels(amdgpu::AsicId::Navi48, 0x9999u, 0x00u);
        const auto badMall = rdna4multi::query_mall_profile(amdgpu::AsicId::Navi48, badCh);
        if (badCh == 0u && !badMall.valid) {
            record("unknown-sku-mall-failclosed");
        } else {
            g_failures++;
        }
    }

    return count;
}

/* ---- Category 6: Triple-Display Dynamic Lifecycle Storm ----
 * Exercises:
 *   (a) Runtime 3-pipe (1+1+1) -> 4-pipe (2:1 ODM Dual-DSC + 1 + 1) -> 3-pipe switch
 *       while heads 1 & 2 keep flipping continuously.
 *   (b) Atomic HDR10 MPCC_OGAM double-buffer bank swaps (RAMA <-> RAMB x 4) on active 2:1 ODM pair.
 *   (c) Rotating HPD unplug/replug across all 3 heads (DP, HDMI FRL, HDMI TMDS).
 *   (d) Full S3 D3cold -> D0 with VRAM poison & 3-head 4-pipe restoration.
 */
void run_cat6_dynamic_lifecycle_storm() {
    rdna4_emu_device_t dev;
    CHECK_VOID(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, nullptr));

    rdna4det::Hw detHw {};
    detHw.cookie = &dev;
    detHw.rdSeg2 = cb_rd_seg2;
    detHw.wrSeg2 = cb_wr_seg2;
    detHw.rdSeg1 = cb_rd_seg1;
    detHw.wrSeg1 = cb_wr_seg1;
    detHw.rdSeg3 = cb_rd_seg3;
    detHw.wrSeg3 = cb_wr_seg3;
    detHw.delayUs = cb_delay_us;
    struct dcn41_hdmi_frl_io frlIo = { &dev, cb_frl_rd_seg, cb_frl_wr_seg, cb_delay_us };

    /* Attach 3 sinks: Port 0 = DP 2.1 (4K60 -> 4K240 ODM), Port 1 = DP 1.4 1440p165, Port 2 = HDMI 2.1 FRL 4K120 */
    const auto t0_60  = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
    const auto t0_240 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 240u);
    const auto t1     = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 165u);
    const auto t2     = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u);

    const auto e0 = make_edid_spec(kProfiles[P_DP21_4K_240_U20_ODM], t0_240);
    const auto e1 = make_edid_spec(kProfiles[P_DP14_1440P_165_VRR], t1);
    const auto e2 = make_edid_spec(kProfiles[P_HDMI21_4K_120_FRL5_10B], t2);

    CHECK_VOID(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &e0, RDNA4_FRL_NONE));
    CHECK_VOID(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_DP_SST, &e1, RDNA4_FRL_NONE));
    CHECK_VOID(rdna4_dcn4_attach_sink(&dev.dcn, 2u, RDNA4_PORT_HDMI_FRL, &e2, RDNA4_FRL_4X10));
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, rdna4aux::kDpLinkRateUhbr20, 4u);
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);
    rdna4_frl_rate_t frlGot = RDNA4_FRL_NONE;
    CHECK_VOID(rdna4_dcn4_hdmi_train_frl(&dev.dcn, 2u, RDNA4_FRL_4X10, &frlGot) && frlGot == RDNA4_FRL_4X10);

    /* (a) Initial 3-pipe steady state: pipes 0 (head 0), 1 (head 1), 2 (head 2); pipe 3 idle */
    power_on_pipe(&dev, 0u);
    power_on_pipe(&dev, 1u);
    power_on_pipe(&dev, 2u);
    rdna4det::CrbPlan crb3 {};
    crb3.status = rdna4det::kOk;
    crb3.compbufSegs = 4u;
    crb3.detSegs[0] = 6u; crb3.detSegs[1] = 6u; crb3.detSegs[2] = 5u; crb3.detSegs[3] = 0u;
    CHECK_VOID(rdna4det::program_multi_pipe_det(detHw, crb3) == rdna4det::kOk);

    CHECK_VOID(program_pipe_surface(&dev, 0u, 0u, 3840u, RDNA4_PIXFMT_RGBA16F, true,
                                    0x0000100004000000ULL, 0x04000000ULL));
    CHECK_VOID(program_pipe_surface(&dev, 1u, 1u, 2560u, RDNA4_PIXFMT_ARGB2101010, true,
                                    0x000010000C000000ULL, 0x0C000000ULL));
    CHECK_VOID(program_pipe_surface(&dev, 2u, 2u, 3840u, RDNA4_PIXFMT_ARGB2101010, true,
                                    0x0000100014000000ULL, 0x14000000ULL));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Fu + 0u * 0x80u, static_cast<uint32_t>(t0_60.vTotal()) - 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Fu + 1u * 0x80u, static_cast<uint32_t>(t1.vTotal()) - 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Fu + 2u * 0x80u, static_cast<uint32_t>(t2.vTotal()) - 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 0u * 0x80u, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 1u * 0x80u, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 2u * 0x80u, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u + 0u * 0x124u, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u + 1u * 0x124u, 1u));

    /* Bring up HPO HDMI 2.1 FRL on head 2 (OTG2 -> PHY2) */
    const auto hcaps2 = make_hdmi_caps(kProfiles[P_HDMI21_4K_120_FRL5_10B]);
    rdna4hdmiauto::ScdcProbe scdc2 {};
    scdc2.attempted = true; scdc2.readable = true; scdc2.sinkVersion = 1u;
    const auto hp2 = rdna4hdmi::plan_hdmi_mode(t2, hcaps2, scdc2, 10u, true, true);
    CHECK_VOID(hp2.status == rdna4hdmi::HdmiPlanStatus::Ok && hp2.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
    struct dcn41_hpo_hdmi_stream_cfg scfg2 {};
    scfg2.otg = 2u; scfg2.phy = 2u; scfg2.bpc = 10u;
    scfg2.pixel_encoding = DCN41_FRL_ENC_RGB444; scfg2.compressed = 0u;
    scfg2.tb = hp2.tbParams;
    CHECK_VOID(dcn41_hpo_hdmi_enable_stream_clocks(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 2u, true));
    CHECK_VOID(dcn41_hpo_hdmi_enable_char_clocks(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_link_enable(&frlIo, 5u, true) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_configure(&frlIo, &scfg2) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_enable(&frlIo, &scfg2) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_set_avmute(&frlIo, false) == DCN41_FRL_OK);

    rdna4_emu_tick_frame(&dev);
    CHECK_VOID(rdna4_dcn4_check_invariants(&dev.dcn) && dev.traps.total_recorded == 0u);

    /* (a2) Runtime 3-pipe -> 4-pipe 2:1 ODM Dual-DSC switch on head 0 (pipes 0+3) while heads 1 & 2 flip! */
    power_on_pipe(&dev, 3u);
    power_on_dsc(&dev, 0u);
    power_on_dsc(&dev, 3u);
    rdna4det::CrbPlan crb4 {};
    crb4.status = rdna4det::kOk;
    crb4.compbufSegs = 5u;
    crb4.detSegs[0] = 4u; crb4.detSegs[1] = 4u; crb4.detSegs[2] = 4u; crb4.detSegs[3] = 4u;
    CHECK_VOID(rdna4det::program_multi_pipe_det(detHw, crb4) == rdna4det::kOk);

    const auto odm03 = rdna4multi::compute_odm_combine_regs(0u, 0u, 3u, 3840u, 2160u, true);
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B89u, 1u)); /* OTG0 atomic master lock */
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACBu, odm03.optcDataSourceSelect));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACEu, 1920u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Eu, odm03.otgHTimingCntl));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Fu, static_cast<uint32_t>(t0_240.vTotal()) - 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 0u * 0x5Cu, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 0u * 0x5Cu + 0x14u, 1920u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 3u * 0x5Cu, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 3u * 0x5Cu + 0x14u, 1920u));
    CHECK_VOID(program_pipe_surface(&dev, 3u, 0u, 3840u, RDNA4_PIXFMT_RGBA16F, true,
                                    0x0000100004000000ULL, 0x04000000ULL));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B89u, 0u)); /* OTG0 unlock */

    /* (b) Atomic HDR10 MPCC_OGAM double-buffer bank swaps (RAMA <-> RAMB x 4) on ODM pair 0+3
     * while heads 1 & 2 continuously flip ping-pong buffers! */
    for (uint32_t step = 0u; step < 4u; ++step) {
        const uint32_t nextBank = step & 1u;
        CHECK_VOID(commit_ogam_hdr10(&dev, 0u, 0u, true, 3u, nextBank));
        const uint64_t fb1 = 0x000010000C000000ULL + ((step & 1u) ? 0x01000000ULL : 0ULL);
        const uint64_t fb2 = 0x0000100014000000ULL + ((step & 1u) ? 0x01000000ULL : 0ULL);
        CHECK_VOID(map_dcc_vram(&dev, 4u + (step & 1u), fb1, 0x0C000000ULL + ((step & 1u) ? 0x01000000ULL : 0ULL)));
        CHECK_VOID(map_dcc_vram(&dev, 6u + (step & 1u), fb2, 0x14000000ULL + ((step & 1u) ? 0x01000000ULL : 0ULL)));
        CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Au + 1u * 0x00DCu, static_cast<uint32_t>(fb1)));
        CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Bu + 1u * 0x00DCu, static_cast<uint32_t>(fb1 >> 32)));
        CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Au + 2u * 0x00DCu, static_cast<uint32_t>(fb2)));
        CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Bu + 2u * 0x00DCu, static_cast<uint32_t>(fb2 >> 32)));
        rdna4_emu_tick_frame(&dev);
        CHECK_VOID(dev.dcn.pipes[0].ogam_bank_cur == nextBank && dev.dcn.pipes[3].ogam_bank_cur == nextBank);
        CHECK_VOID(dev.dcn.pipes[1].earliest_inuse_addr == fb1);
        CHECK_VOID(dev.dcn.pipes[2].earliest_inuse_addr == fb2);
    }
    CHECK_VOID(rdna4_dcn4_check_invariants(&dev.dcn) && dev.traps.total_recorded == 0u);

    /* (c) Rotating HPD unplug/replug across all 3 heads without disturbing surviving heads */
    /* Head 2 (HDMI FRL) clean teardown -> unplug -> replug -> re-enable */
    CHECK_VOID(dcn41_hpo_hdmi_stream_disable(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_link_disable(&frlIo) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_disable_char_clocks(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 2u, false));
    CHECK_VOID(dcn41_hpo_hdmi_disable_clocks(&frlIo, 2u, 2u) == DCN41_FRL_OK);
    rdna4_dcn4_hotplug(&dev.dcn, 2u, false, false);
    rdna4_emu_tick_frame(&dev); /* Heads 0 (ODM) & 1 continue undisturbed */
    CHECK_VOID(rdna4_dcn4_attach_sink(&dev.dcn, 2u, RDNA4_PORT_HDMI_FRL, &e2, RDNA4_FRL_4X10));
    rdna4_dcn4_hotplug(&dev.dcn, 2u, true, false);
    CHECK_VOID(rdna4_dcn4_hdmi_train_frl(&dev.dcn, 2u, RDNA4_FRL_4X10, &frlGot));
    CHECK_VOID(dcn41_hpo_hdmi_enable_stream_clocks(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 2u, true));
    CHECK_VOID(dcn41_hpo_hdmi_enable_char_clocks(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_link_enable(&frlIo, 5u, true) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_configure(&frlIo, &scfg2) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_enable(&frlIo, &scfg2) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_set_avmute(&frlIo, false) == DCN41_FRL_OK);

    /* Head 1 (DP) unplug -> replug -> re-enable */
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u + 1u * 0x124u, 0u));
    rdna4_dcn4_hotplug(&dev.dcn, 1u, false, false);
    rdna4_emu_tick_frame(&dev);
    CHECK_VOID(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_DP_SST, &e1, RDNA4_FRL_NONE));
    rdna4_dcn4_hotplug(&dev.dcn, 1u, true, false);
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u + 1u * 0x124u, 1u));

    /* Head 0 (DP ODM) unplug -> switch back to 3-pipe -> replug */
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u, 0u));
    rdna4_dcn4_hotplug(&dev.dcn, 0u, false, false);
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACBu, 0u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACEu, 3840u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 0u * 0x5Cu, 0u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 3u * 0x5Cu, 0u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x05F4u + 3u * 0x00DCu, 1u)); /* Blank pipe 3 */
    CHECK_VOID(rdna4det::program_multi_pipe_det(detHw, crb3) == rdna4det::kOk);
    rdna4_emu_tick_frame(&dev);
    CHECK_VOID(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &e0, RDNA4_FRL_NONE));
    rdna4_dcn4_hotplug(&dev.dcn, 0u, true, false);
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, rdna4aux::kDpLinkRateUhbr20, 4u);
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u, 1u));
    rdna4_emu_tick_frame(&dev);
    CHECK_VOID(rdna4_dcn4_check_invariants(&dev.dcn) && dev.traps.total_recorded == 0u);

    /* (d) Full S3 D3cold -> D0 with VRAM poison + full 3-head (4-pipe ODM+1+1) restoration */
    CHECK_VOID(dcn41_hpo_hdmi_stream_disable(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_link_disable(&frlIo) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_disable_char_clocks(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 2u, false));
    CHECK_VOID(dcn41_hpo_hdmi_disable_clocks(&frlIo, 2u, 2u) == DCN41_FRL_OK);

    rdna4_emu_s3_enter_d3cold(&dev, true, 0xDEADBEEFu);
    rdna4_emu_s3_resume_d0(&dev);

    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, rdna4aux::kDpLinkRateUhbr20, 4u);
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);
    CHECK_VOID(rdna4_dcn4_hdmi_train_frl(&dev.dcn, 2u, RDNA4_FRL_4X10, &frlGot));

    for (uint32_t p = 0u; p < 4u; ++p) power_on_pipe(&dev, p);
    power_on_dsc(&dev, 0u);
    power_on_dsc(&dev, 3u);
    CHECK_VOID(rdna4det::program_multi_pipe_det(detHw, crb4) == rdna4det::kOk);

    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACBu, odm03.optcDataSourceSelect));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACEu, 1920u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Eu, odm03.otgHTimingCntl));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 0u * 0x5Cu, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 0u * 0x5Cu + 0x14u, 1920u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 3u * 0x5Cu, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x3000u + 3u * 0x5Cu + 0x14u, 1920u));

    CHECK_VOID(program_pipe_surface(&dev, 0u, 0u, 3840u, RDNA4_PIXFMT_RGBA16F, true,
                                    0x0000100004000000ULL, 0x04000000ULL));
    CHECK_VOID(program_pipe_surface(&dev, 3u, 0u, 3840u, RDNA4_PIXFMT_RGBA16F, true,
                                    0x0000100004000000ULL, 0x04000000ULL));
    CHECK_VOID(program_pipe_surface(&dev, 1u, 1u, 2560u, RDNA4_PIXFMT_ARGB2101010, true,
                                    0x000010000C000000ULL, 0x0C000000ULL));
    CHECK_VOID(program_pipe_surface(&dev, 2u, 2u, 3840u, RDNA4_PIXFMT_ARGB2101010, true,
                                    0x0000100014000000ULL, 0x14000000ULL));

    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 0u * 0x80u, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 1u * 0x80u, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 2u * 0x80u, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u + 0u * 0x124u, 1u));
    CHECK_VOID(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u + 1u * 0x124u, 1u));

    CHECK_VOID(dcn41_hpo_hdmi_enable_stream_clocks(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(rdna4_dcn4_set_phy_frl_enabled(&dev.dcn, 2u, true));
    CHECK_VOID(dcn41_hpo_hdmi_enable_char_clocks(&frlIo, 2u) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_link_enable(&frlIo, 5u, true) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_configure(&frlIo, &scfg2) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_enable(&frlIo, &scfg2) == DCN41_FRL_OK);
    CHECK_VOID(dcn41_hpo_hdmi_stream_set_avmute(&frlIo, false) == DCN41_FRL_OK);

    CHECK_VOID(commit_ogam_hdr10(&dev, 0u, 0u, true, 3u, 1u));
    for (uint32_t f = 0u; f < 3u; ++f) {
        rdna4_emu_tick_frame(&dev);
    }
    CHECK_VOID(rdna4_dcn4_check_invariants(&dev.dcn));
    CHECK_VOID(dev.traps.total_recorded == 0u);

    rdna4_emu_destroy(&dev);
}

} // namespace

int main() {
    const auto t0 = std::chrono::steady_clock::now();
    std::set<std::string> dedupKeys;

    printf("3-Display & 140+ Heterogeneous Topology Matrix CI:\n");
    const uint32_t c1 = run_cat1_single_display(dedupKeys);
    printf("  [PASS] Category 1 (Single-Display Sweep):                %u combinations\n", c1);
    const uint32_t c2 = run_cat2_dual_display(dedupKeys);
    printf("  [PASS] Category 2 (Dual-Display Heterogeneous Pairs):    %u combinations\n", c2);
    const uint32_t c3 = run_cat3_triple_3pipe(dedupKeys);
    printf("  [PASS] Category 3 (Triple-Display 3-Pipe 1+1+1):         %u combinations\n", c3);
    const uint32_t c4 = run_cat4_triple_4pipe_odm(dedupKeys);
    printf("  [PASS] Category 4 (Triple-Display 4-Pipe 2:1 ODM+1+1):   %u combinations\n", c4);
    const uint32_t c5 = run_cat5_fail_closed_and_arbitration(dedupKeys);
    printf("  [PASS] Category 5 (Fail-Closed & Arbitration Matrix):    %u combinations\n", c5);
    run_cat6_dynamic_lifecycle_storm();
    printf("  [PASS] Category 6 (Triple-Display Dynamic Storm):        4 lifecycle scenarios\n");

    const uint32_t uniqueCombos = static_cast<uint32_t>(dedupKeys.size());
    const uint32_t sumCombos = c1 + c2 + c3 + c4 + c5;
    const auto t1 = std::chrono::steady_clock::now();
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    if (uniqueCombos < 140u || uniqueCombos != sumCombos) {
        fprintf(stderr, "  [FAIL] Expected >=140 unique combos (got unique=%u sum=%u)\n",
                uniqueCombos, sumCombos);
        g_failures++;
    }

    printf("Topology Matrix CI summary: %u unique combinations (0 traps, %lld ms) -> %s\n",
           uniqueCombos, static_cast<long long>(elapsedMs),
           (g_failures == 0) ? "PASSED" : "FAILED");
    return (g_failures == 0) ? 0 : 1;
}
