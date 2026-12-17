/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_multidisplay_stress.cpp: Heterogeneous Multi-Display Stress Simulation
 * Matrix directly linking Garnet's real pure C/C++ DCN 4.01 logic
 * (dcn41_det_pure.h, dcn41_hpd_pure.h, dcn41_dpms_pure.h,
 *  dcn_secondary_plane_pure.h, dcn_hdmi_modeset_pure.h, dcn_odm_mst_pure.h,
 *  dcn_vrr_pure.h, dcn41_gamma_pure.h, dcn41_fams2_pure.h, dcn41_atom_pure.h,
 *  dp_binding.h, edid_modes_pure.h, dcn41_multihead_dml.h)
 * against the modular virtual rdna4_dcn4 hardware.
 */
#include "rdna4_emu_device.h"

#include "dcn41_atom_pure.h"
#include "dcn41_det_pure.h"
#include "dcn41_dpms_pure.h"
#include "dcn41_fams2_pure.h"
#include "dcn41_gamma_pure.h"
#include "dcn41_hpd_pure.h"
#include "dcn41_multihead_dml.h"
#include "dcn_hdmi_modeset_pure.h"
#include "dcn_odm_mst_pure.h"
#include "dcn_secondary_plane_pure.h"
#include "dcn_vrr_pure.h"
#include "dp_binding.h"
#include "edid_modes_pure.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

uint32_t g_tests_run = 0u;
uint32_t g_tests_passed = 0u;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __func__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    g_tests_run++; \
    fn(); \
    g_tests_passed++; \
    std::printf("  [PASS] %s\n", #fn); \
} while (0)

/* ---- Bridges connecting Garnet pure DCN Hw callbacks directly to rdna4_emu_device_t ---- */
uint32_t cb_rd_seg1(void *cookie, uint32_t off) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_read_seg(&dev->dcn, 1u, off);
}
bool cb_wr_seg1(void *cookie, uint32_t off, uint32_t val) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_write_seg(&dev->dcn, 1u, off, val);
}
uint32_t cb_rd_seg2(void *cookie, uint32_t off) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_read_seg(&dev->dcn, 2u, off);
}
bool cb_wr_seg2(void *cookie, uint32_t off, uint32_t val) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_write_seg(&dev->dcn, 2u, off, val);
}
uint32_t cb_rd_seg3(void *cookie, uint32_t off) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_read_seg(&dev->dcn, 3u, off);
}
bool cb_wr_seg3(void *cookie, uint32_t off, uint32_t val) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_write_seg(&dev->dcn, 3u, off, val);
}
void cb_delay_us(void *cookie, uint32_t us) {
    (void)cookie; (void)us;
}

rdna4det::Hw make_det_hw(rdna4_emu_device_t *dev) {
    rdna4det::Hw hw {};
    hw.cookie = dev;
    hw.rdSeg1 = cb_rd_seg1;
    hw.wrSeg1 = cb_wr_seg1;
    hw.rdSeg2 = cb_rd_seg2;
    hw.wrSeg2 = cb_wr_seg2;
    hw.rdSeg3 = cb_rd_seg3;
    hw.wrSeg3 = cb_wr_seg3;
    hw.delayUs = cb_delay_us;
    return hw;
}

void power_on_pipe(rdna4_emu_device_t *dev, uint32_t pipe) {
    const uint32_t pg_cfg = 0x0080u + pipe * 2u;
    const uint32_t pg_stat = 0x0081u + pipe * 2u;
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, pg_cfg, 1u)); /* FORCEON */
    CHECK((rdna4_dcn4_read_seg(&dev->dcn, 2u, pg_stat) & 0xC0000000u) == 0u);
}

void power_gate_pipe(rdna4_emu_device_t *dev, uint32_t pipe) {
    const uint32_t pg_cfg = 0x0080u + pipe * 2u;
    const uint32_t pg_stat = 0x0081u + pipe * 2u;
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, pg_cfg, 0x00000100u)); /* GATE */
    CHECK((rdna4_dcn4_read_seg(&dev->dcn, 2u, pg_stat) & 0xC0000000u) == 0x80000000u);
}

void enable_pipe_scanout(rdna4_emu_device_t *dev, uint32_t pipe, uint32_t port,
                         uint64_t surf_mc, uint32_t pitch_px, uint32_t pixfmt,
                         uint32_t vtotal) {
    power_on_pipe(dev, pipe);
    const uint32_t otg_base = 0x1B2Au + pipe * 0x80u;
    const uint32_t hubp_off = pipe * 0x00DCu;
    const uint32_t dpp_off  = pipe * 0x016Bu;

    /* Atomic master lock -> program HUBP/CNVC/OTG -> unlock */
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x1B89u + pipe * 0x80u, 1u));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x05F4u + hubp_off, 0u)); /* unblank */
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x0607u + hubp_off, pitch_px - 1u));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x060Au + hubp_off, static_cast<uint32_t>(surf_mc)));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x060Bu + hubp_off, static_cast<uint32_t>(surf_mc >> 32)));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x0CCFu + dpp_off, pixfmt));
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, otg_base + 5u, vtotal - 1u)); /* OTG_V_TOTAL */
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x1B43u + pipe * 0x80u, 1u)); /* OTG_CONTROL MASTER_EN */
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x2122u + port * 0x124u, 1u)); /* DP/DIG stream enable */
    CHECK(rdna4_dcn4_write_seg(&dev->dcn, 2u, 0x1B89u + pipe * 0x80u, 0u)); /* unlock */
}

/* ---- Canonical Monitor EDID Presets ---- */
rdna4_edid_spec_t preset_2560x1600_240_hdr10() {
    rdna4_edid_spec_t s {};
    s.mfg_id = 0x1E6Du; s.product_code = 0x1600u; s.serial_number = 0x11001u;
    s.monitor_name = "QHD240-HDR10";
    s.width = 2560u; s.height = 1600u; s.refresh_hz = 240u; s.pixel_clock_khz = 1104000u;
    s.hblank = 160u; s.vblank = 90u; s.bpc = 10u; s.total_blocks = 2u;
    s.hdr10 = true; s.vrr = true; s.vrr_min_hz = 48u; s.vrr_max_hz = 240u; s.dsc_12 = true;
    return s;
}

rdna4_edid_spec_t preset_4k60_tmds() {
    rdna4_edid_spec_t s {};
    s.mfg_id = 0x10ACu; s.product_code = 0x4060u; s.serial_number = 0x22001u;
    s.monitor_name = "UHD60-TMDS";
    s.width = 3840u; s.height = 2160u; s.refresh_hz = 60u; s.pixel_clock_khz = 594000u;
    s.hblank = 560u; s.vblank = 90u; s.bpc = 8u; s.total_blocks = 2u;
    s.max_frl_rate = RDNA4_FRL_NONE;
    return s;
}

rdna4_edid_spec_t preset_4k160_frl_dsc() {
    rdna4_edid_spec_t s {};
    s.mfg_id = 0x06B3u; s.product_code = 0x4160u; s.serial_number = 0x33001u;
    s.monitor_name = "UHD160-FRL";
    s.width = 3840u; s.height = 2160u; s.refresh_hz = 160u; s.pixel_clock_khz = 1480000u;
    s.hblank = 160u; s.vblank = 152u; s.bpc = 10u; s.total_blocks = 4u; /* HF-EEODB 4-block */
    s.hdr10 = true; s.vrr = true; s.vrr_min_hz = 48u; s.vrr_max_hz = 160u;
    s.dsc_12 = true; s.max_frl_rate = RDNA4_FRL_4X12;
    return s;
}

rdna4_edid_spec_t preset_5120x1440_240_odm() {
    rdna4_edid_spec_t s {};
    s.mfg_id = 0x4C2Du; s.product_code = 0x5120u; s.serial_number = 0x44001u;
    s.monitor_name = "UWQHD-240";
    s.width = 5120u; s.height = 1440u; s.refresh_hz = 240u; s.pixel_clock_khz = 1920000u;
    s.hblank = 160u; s.vblank = 100u; s.bpc = 10u; s.total_blocks = 4u;
    s.hdr10 = true; s.vrr = true; s.vrr_min_hz = 48u; s.vrr_max_hz = 240u; s.dsc_12 = true;
    return s;
}

rdna4_edid_spec_t preset_5k60_8block_eeodb() {
    rdna4_edid_spec_t s {};
    s.mfg_id = 0x0610u; s.product_code = 0x5128u; s.serial_number = 0x55001u;
    s.monitor_name = "STUDIO-5K60";
    s.width = 5120u; s.height = 2880u; s.refresh_hz = 60u; s.pixel_clock_khz = 945000u;
    s.hblank = 160u; s.vblank = 90u; s.bpc = 10u; s.total_blocks = 8u; /* Max 8-block HF-EEODB */
    s.dsc_12 = true;
    return s;
}

rdna4_edid_spec_t preset_1080p_portrait() {
    rdna4_edid_spec_t s {};
    s.mfg_id = 0x22F0u; s.product_code = 0x1080u; s.serial_number = 0x66001u;
    s.monitor_name = "PORTRAIT-FHD";
    s.width = 1080u; s.height = 1920u; s.refresh_hz = 60u; s.pixel_clock_khz = 148500u;
    s.hblank = 160u; s.vblank = 45u; s.bpc = 8u; s.total_blocks = 2u;
    return s;
}

/* ---- Test 1: Synthetic VBIOS ROM validated by Garnet's real AtomBIOS & dp_binding parser ---- */
void test_atombios_direct_path_binding_both_skus() {
    const rdna4_sku_id_t skus[2] = { RDNA4_SKU_NAVI44_FULL_BAR, RDNA4_SKU_NAVI48_16G_FULL_BAR };
    for (int i = 0; i < 2; ++i) {
        rdna4_emu_device_t dev;
        CHECK(rdna4_emu_init(&dev, skus[i], nullptr));
        size_t rom_len = 0u;
        const uint8_t *rom = rdna4_pci_get_rom(&dev.pci, &rom_len);

        rdna4atom::PciIdentity pci {};
        pci.vendor = dev.sku->vendor_id;
        pci.device = dev.sku->device_id;
        pci.subVendor = dev.sku->subsys_vendor_id;
        pci.subDevice = dev.sku->subsys_device_id;
        rdna4atom::Board board {};
        CHECK(rdna4atom::parse_rom(rom, rom_len, pci, board));
        CHECK(board.channels == dev.sku->umc_channels);
        CHECK(board.crystalKhz == 100000u);

        rdna4atom::DisplayTopology topo {};
        CHECK(rdna4atom::parse_display_topology(rom, rom_len, topo));
        CHECK(topo.dpCount == dev.sku->dp_port_count);
        CHECK(topo.hdmiCount == dev.sku->hdmi_port_count);
        for (uint8_t c = 0u; c < topo.count; ++c) {
            const bool direct = rdna4_binding_direct_path(
                rom, rom_len, topo.displayObjectInfoOffset,
                topo.connectors[c].connectorObjId, topo.connectors[c].encoderObjId) != 0;
            CHECK(direct == topo.connectors[c].directPath);
        }
        rdna4_emu_destroy(&dev);
    }
}

/* ---- Test 2: Single-Pipe 16:10 2560x1600@240Hz DSC HDR10 + DET Pure + OGAM Double-Buffer ---- */
void test_single_pipe_2560x1600_240_det_and_ogam() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, nullptr));

    const auto edid = preset_2560x1600_240_hdr10();
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &edid, RDNA4_FRL_NONE));
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);

    /* Enable OTG0 + HUBP0 scanning FP16 (pixfmt=25) surface */
    enable_pipe_scanout(&dev, 0u, 0u, RDNA4_VRAM_MC_BASE + 0x04000000ULL,
                        2560u, RDNA4_PIXFMT_RGBA16F, 1690u);

    /* Run Garnet's real dcn41_det_pure.h expand_single_pipe_det(0, 9) against virtual DCN! */
    const auto det_hw = make_det_hw(&dev);
    const auto res = rdna4det::expand_single_pipe_det(det_hw, 0u, 9u);
    CHECK(res.status == rdna4det::kOk);
    CHECK(res.det0Before == 3u && res.det0After == 9u);
    CHECK(dev.dcn.pipes[0].det_current_segs == 9u);

    /* Verify valid MPCC_OGAM double-buffered RAMA -> RAMB swap (zero traps!) */
    const uint32_t ogam0 = DCN41_MPCC_OGAM0_BASE_OFF;
    /* Program RAMA while in bypass -> switch to RAMA */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_LUT_CONTROL, 0x07u)); /* host_sel=0 (RAMA) */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_LUT_DATA, 0x1F000u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_CONTROL, 2u)); /* MODE=RAM, SELECT=RAMA(0) */
    rdna4_emu_tick_frame(&dev);
    CHECK(dev.dcn.pipes[0].ogam_mode_cur == 2u && dev.dcn.pipes[0].ogam_bank_cur == 0u);

    /* Now write inactive bank RAMB (host_sel=1) -> swap to RAMB -> zero traps! */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_LUT_CONTROL, (1u << 6) | 0x07u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_LUT_DATA, 0x1E000u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_CONTROL, 2u | (1u << 2))); /* SELECT=RAMB */
    rdna4_emu_tick_frame(&dev);
    CHECK(dev.dcn.pipes[0].ogam_bank_cur == 1u);
    CHECK(dev.traps.total_recorded == 0u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 3: HDMI 2.0 4K60 TMDS + HDMI 2.1 4K160 FRL + Degraded-Cable Fallback + SCDC CED ---- */
void test_hdmi_tmds_frl_degraded_cable_and_ced() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, nullptr));

    /* Port 2: 4K60 TMDS (>340 MHz scrambling + 1/40 clock ratio) */
    const auto edid_tmds = preset_4k60_tmds();
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 2u, RDNA4_PORT_HDMI_TMDS, &edid_tmds, RDNA4_FRL_NONE));
    CHECK(rdna4_dcn4_scdc_write(&dev.dcn, 2u, rdna4hdmi::kScdcTmdsConfig,
                                rdna4hdmi::kScdcTmdsScrambleEn | rdna4hdmi::kScdcTmdsBitClkRatio40));
    uint8_t scdc20 = 0u;
    CHECK(rdna4_dcn4_scdc_read(&dev.dcn, 2u, rdna4hdmi::kScdcTmdsConfig, &scdc20));
    CHECK(scdc20 == 0x03u && dev.dcn.ports[2].scdc.tmds_scrambling_en && dev.dcn.ports[2].scdc.tmds_clk_ratio_40);

    /* Validate Garnet's dcn41_dpms_pure.h classifies HDMI TMDS as HW-DPMS eligible & FRL as fail-closed */
    rdna4aux::ActiveOutput out_tmds {};
    out_tmds.found = true; out_tmds.otg = 2u; out_tmds.dig = 2u; out_tmds.link = 2u; out_tmds.hpd = 2u;
    out_tmds.isDp = false; out_tmds.digMode = rdna4dpms::kDigModeHdmiTmds;
    CHECK(rdna4dpms::classify_output(out_tmds, 0u, 594000u) == rdna4dpms::OutputKind::HdmiTmds);
    CHECK(rdna4dpms::can_hw_dpms(out_tmds, 0u, 594000u));

    rdna4aux::ActiveOutput out_frl = out_tmds;
    out_frl.digMode = rdna4dpms::kDigModeHdmiFrl;
    CHECK(rdna4dpms::classify_output(out_frl, 0u, 1480000u) == rdna4dpms::OutputKind::HdmiFrl);
    CHECK(!rdna4dpms::can_hw_dpms(out_frl, 0u, 1480000u));

    /* Port 3: Degraded-cable FRL fallback matrix: 48->40->32->24->18->TMDS */
    const auto edid_frl = preset_4k160_frl_dsc();
    const rdna4_frl_rate_t ceilings[6] = {
        RDNA4_FRL_4X12, RDNA4_FRL_4X10, RDNA4_FRL_4X8,
        RDNA4_FRL_4X6,  RDNA4_FRL_3X6,  RDNA4_FRL_NONE
    };
    for (int i = 0; i < 6; ++i) {
        CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 3u, RDNA4_PORT_HDMI_FRL, &edid_frl, ceilings[i]));
        rdna4_frl_rate_t achieved = RDNA4_FRL_4X12;
        CHECK(rdna4_dcn4_hdmi_train_frl(&dev.dcn, 3u, RDNA4_FRL_4X12, &achieved));
        CHECK(achieved == ceilings[i]);
        if (ceilings[i] < RDNA4_FRL_4X12) {
            CHECK(dev.dcn.ports[3].scdc.rate_drop_count >= 1u);
        }
    }

    /* SCDC 0x50..0x56 CED error counter injection + valid 8-bit checksum */
    rdna4_dcn4_hdmi_inject_ced(&dev.dcn, 3u, 12u, 345u, 7u, 0u);
    uint8_t ced_sum = 0u;
    for (uint8_t r = 0x50u; r <= 0x56u; ++r) {
        uint8_t v = 0u;
        CHECK(rdna4_dcn4_scdc_read(&dev.dcn, 3u, r, &v));
        ced_sum = static_cast<uint8_t>(ced_sum + v);
    }
    CHECK(ced_sum == 0u);
    uint8_t ch1_lo = 0u, ch1_hi = 0u;
    CHECK(rdna4_dcn4_scdc_read(&dev.dcn, 3u, 0x52u, &ch1_lo));
    CHECK(rdna4_dcn4_scdc_read(&dev.dcn, 3u, 0x53u, &ch1_hi));
    CHECK((((uint16_t)(ch1_hi & 0x7Fu) << 8) | ch1_lo) == 345u);
    CHECK((ch1_hi & 0x80u) != 0u); /* Valid bit */

    /* Exercise Garnet's hardened train_hdmi_frl_link + FrlTrainDiag + FRL fallback planner */
    {
        struct EmuFrlSink {
            uint32_t transientReadNacks { 2u };
            uint8_t  cfg1 { 0u };
            uint8_t  step { 0u };
            uint8_t  lastLtp[4] {};
            uint32_t ltpProgCalls { 0u };
            uint32_t ffeCalls { 0u };
        } sink {};
        rdna4hdmi::HdmiHw h {};
        h.cookie = &sink;
        h.delayUs = [](void *, uint32_t) {};
        h.scdcRead = [](void *c, uint32_t, uint8_t off, uint8_t *dst, uint32_t len) -> bool {
            auto *s = static_cast<EmuFrlSink *>(c);
            if (off == rdna4hdmi::kScdcStatusFlags0 && s->transientReadNacks > 0u) {
                --s->transientReadNacks;
                return false;
            }
            for (uint32_t i = 0u; i < len; ++i) {
                const uint8_t a = static_cast<uint8_t>(off + i);
                if (a == rdna4hdmi::kScdcStatusFlags0) dst[i] = rdna4hdmi::kScdcStatFltReady;
                else if (a == rdna4hdmi::kScdcUpdateFlags0) {
                    if (s->cfg1 == 0u) dst[i] = 0u;
                    else dst[i] = (s->step < 2u) ? rdna4hdmi::kScdcUpdFltUpdate : rdna4hdmi::kScdcUpdFrlStart;
                } else if (a == rdna4hdmi::kScdcStatusFlags1) {
                    dst[i] = (s->step == 0u) ? 0x5Eu : 0x00u; // lane0=0x0E (FFE), lane1=5
                } else if (a == rdna4hdmi::kScdcStatusFlags2) {
                    dst[i] = (s->step == 0u) ? 0xE6u : 0x00u; // lane2=6, lane3=0x0E (FFE)
                } else {
                    dst[i] = 0u;
                }
            }
            return true;
        };
        h.scdcWrite = [](void *c, uint32_t, uint8_t off, const uint8_t *src, uint32_t len) -> bool {
            auto *s = static_cast<EmuFrlSink *>(c);
            for (uint32_t i = 0u; i < len; ++i) {
                const uint8_t a = static_cast<uint8_t>(off + i);
                if (a == rdna4hdmi::kScdcConfig1) s->cfg1 = src[i];
                else if (a == rdna4hdmi::kScdcUpdateFlags0 && (src[i] & rdna4hdmi::kScdcUpdFltUpdate) != 0u && s->cfg1 != 0u) {
                    ++s->step;
                }
            }
            return true;
        };
        h.frlPhyOp = [](void *c, uint32_t action, uint8_t, uint8_t, const uint8_t ltp[4]) -> bool {
            auto *s = static_cast<EmuFrlSink *>(c);
            if (action == 4u) ++s->ffeCalls;
            if (action == 2u && ltp) {
                ++s->ltpProgCalls;
                for (int i = 0; i < 4; ++i) s->lastLtp[i] = ltp[i];
            }
            return true;
        };
        const auto tr = rdna4hdmi::train_hdmi_frl_link(h, 2u, rdna4hdmi::FrlRate::R4x6, rdna4hdmi::FrlRate::R4x6);
        CHECK(tr.status == rdna4hdmi::FrlTrainStatus::Ok && tr.trainedRate == rdna4hdmi::FrlRate::R4x6);
        CHECK(sink.transientReadNacks == 0u && sink.ffeCalls == 1u && sink.ltpProgCalls == 1u);
        CHECK(sink.lastLtp[1] == 5u && sink.lastLtp[2] == 6u);
    }

    rdna4_emu_destroy(&dev);
}

/* ---- Test 4: 4/8-Block HF-EEODB EDID + Corrupted Checksum / Truncation Injection ---- */
void test_hf_eeodb_edid_and_corruption_matrix() {
    uint8_t buf[RDNA4_DCN_EDID_MAX_BYTES];

    /* 4-block HF-EEODB (512 bytes) */
    auto spec4 = preset_4k160_frl_dsc();
    const size_t len4 = rdna4_dcn4_generate_edid(&spec4, buf, sizeof(buf));
    CHECK(len4 == 512u);
    CHECK(buf[126] == 1u);      /* Base ext count = 1; overridden by HF-EEODB */
    CHECK(buf[128 + 5] == 0x78u && buf[128 + 6] == 3u); /* HF-EEODB declares 3 ext blocks -> 4 total */
    for (size_t b = 0u; b < 4u; ++b) {
        CHECK(rdna4_dcn4_edid_block_checksum_ok(buf + b * 128u));
    }

    /* 8-block HF-EEODB (1024 bytes, 5K 5120x2880@60Hz DisplayID 2.0) */
    auto spec8 = preset_5k60_8block_eeodb();
    const size_t len8 = rdna4_dcn4_generate_edid(&spec8, buf, sizeof(buf));
    CHECK(len8 == 1024u);
    CHECK(buf[128 + 5] == 0x78u && buf[128 + 6] == 7u); /* 7 ext blocks -> 8 total */
    for (size_t b = 0u; b < 8u; ++b) {
        CHECK(rdna4_dcn4_edid_block_checksum_ok(buf + b * 128u));
    }
    /* Parse via Garnet's real edid_modes_pure.h parser! */
    rdna4edidmodes::ModeList mlist {};
    const size_t nmodes = rdna4edidmodes::build(buf, len8, 5120u, 2880u, 5120u * 4u, mlist);
    CHECK(nmodes >= 1u && mlist.count >= 1u);

    /* Corrupted block-0 checksum */
    auto bad0 = spec4;
    bad0.corrupt_mode = RDNA4_EDID_BAD_CHECKSUM_BLOCK0;
    CHECK(rdna4_dcn4_generate_edid(&bad0, buf, sizeof(buf)) == 512u);
    CHECK(!rdna4_dcn4_edid_block_checksum_ok(buf));

    /* Corrupted last-block checksum */
    auto bad_last = spec8;
    bad_last.corrupt_mode = RDNA4_EDID_BAD_CHECKSUM_LAST_BLOCK;
    CHECK(rdna4_dcn4_generate_edid(&bad_last, buf, sizeof(buf)) == 1024u);
    CHECK(rdna4_dcn4_edid_block_checksum_ok(buf));
    CHECK(!rdna4_dcn4_edid_block_checksum_ok(buf + 7u * 128u));

    /* Truncated EDID */
    auto trunc = spec4;
    trunc.corrupt_mode = RDNA4_EDID_TRUNCATED_BLOCK;
    const size_t tlen = rdna4_dcn4_generate_edid(&trunc, buf, sizeof(buf));
    CHECK(tlen > 0u && (tlen % 128u) != 0u);
}

/* ---- Test 5: 32:9 5120x1440@240Hz (2:1 ODM), DP MST 2-Display Daisy Chain, DUAL_SAME_GEOM ---- */
void test_odm_2to1_mst_daisy_chain_and_dual_same_geom() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, nullptr));

    /* 1. 32:9 5120x1440@240Hz 2:1 ODM Combine (pipes 0+1 share one surface legitimately!) */
    const auto edid_uw = preset_5120x1440_240_odm();
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &edid_uw, RDNA4_FRL_NONE));
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);

    /* Configure OPTC0_DATA_SOURCE_SELECT for 2:1 ODM combining pipes 0 and 1 */
    const uint32_t odm_src = 1u | (0u << 16) | (1u << 20);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1ACBu, odm_src));
    const uint64_t uw_fb = RDNA4_VRAM_MC_BASE + 0x05000000ULL;
    enable_pipe_scanout(&dev, 0u, 0u, uw_fb, 5120u, RDNA4_PIXFMT_ARGB2101010, 1540u);
    enable_pipe_scanout(&dev, 1u, 0u, uw_fb, 5120u, RDNA4_PIXFMT_ARGB2101010, 1540u);

    /* Verify Garnet's dcn41_det_pure.h REFUSES to shrink ODM partner pipe! */
    const auto det_hw = make_det_hw(&dev);
    CHECK(rdna4det::expand_single_pipe_det(det_hw, 0u, 9u).status == rdna4det::kSkippedMultiPipe);
    /* Verify virtual DCN invariant checker allows shared surface across ODM partner pipes! */
    rdna4_emu_tick_frame(&dev);
    CHECK(dev.traps.total_recorded == 0u);

    /* 2. DP MST 2-display daisy chain on Port 1 */
    const auto edid_mst_a = preset_4k60_tmds();
    auto edid_mst_b = preset_1080p_portrait();
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_DP_MST, &edid_mst_a, RDNA4_FRL_NONE));
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);
    CHECK(rdna4_dcn4_attach_mst_sink(&dev.dcn, 1u, 0u, &edid_mst_a, 1800u));
    CHECK(rdna4_dcn4_attach_mst_sink(&dev.dcn, 1u, 1u, &edid_mst_b, 600u));
    CHECK(rdna4_dcn4_mst_allocate_vcpi(&dev.dcn, 1u, 0u, 1u, 28u));
    CHECK(rdna4_dcn4_mst_allocate_vcpi(&dev.dcn, 1u, 1u, 2u, 12u));
    CHECK(dev.dcn.ports[1].mst_enabled && dev.dcn.ports[1].mst_sink_count == 2u);
    /* Verify VCPI overflow beyond 63 MTP slots is rejected */
    CHECK(!rdna4_dcn4_mst_allocate_vcpi(&dev.dcn, 1u, 1u, 3u, 30u));

    /* 3. DUAL_SAME_GEOM (two identical 2560x1440@144Hz monitors with distinct buffers) */
    rdna4_emu_reset(&dev);
    rdna4_edid_spec_t g1 {};
    g1.mfg_id = 0x1E6Du; g1.product_code = 0x2744u; g1.serial_number = 0xAAA1u;
    g1.monitor_name = "DUAL-A"; g1.width = 2560u; g1.height = 1440u; g1.refresh_hz = 144u;
    g1.pixel_clock_khz = 592000u; g1.bpc = 8u; g1.total_blocks = 2u;
    rdna4_edid_spec_t g2 = g1;
    g2.serial_number = 0xAAA2u; g2.monitor_name = "DUAL-B";
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &g1, RDNA4_FRL_NONE));
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_DP_SST, &g2, RDNA4_FRL_NONE));
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);

    /* Allocate 4 COMPBUF + 8 DET0 + 8 DET1 = 20 <= 21 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BAu, 4u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BBu, 8u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BCu, 8u));
    enable_pipe_scanout(&dev, 0u, 0u, RDNA4_VRAM_MC_BASE + 0x06000000ULL, 2560u, RDNA4_PIXFMT_ARGB8888, 1481u);
    enable_pipe_scanout(&dev, 1u, 1u, RDNA4_VRAM_MC_BASE + 0x08000000ULL, 2560u, RDNA4_PIXFMT_ARGB8888, 1481u);
    rdna4_emu_tick_frame(&dev);
    CHECK(dev.traps.total_recorded == 0u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 6: Full 4-Head Heterogeneous Topology + Dynamic Stress Storms ---- */
void test_four_head_topology_and_dynamic_storms() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, nullptr));

    /* Storm A: Single-HDMI cold boot -> DP hotplug -> expand to 4 heterogeneous displays */
    const auto edid_hdmi0 = preset_4k60_tmds();
    const auto edid_dp0   = preset_2560x1600_240_hdr10();
    const auto edid_port  = preset_1080p_portrait();
    const auto edid_frl   = preset_4k160_frl_dsc();

    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_HDMI_TMDS, &edid_hdmi0, RDNA4_FRL_NONE));
    CHECK(rdna4_dcn4_scdc_write(&dev.dcn, 0u, 0x20u, 0x03u));
    enable_pipe_scanout(&dev, 0u, 0u, RDNA4_VRAM_MC_BASE + 0x04000000ULL, 3840u, RDNA4_PIXFMT_ARGB8888, 2250u);
    rdna4_emu_tick_frame(&dev);

    /* Hotplug DP0, Portrait DP1, and 4K160 HDMI FRL */
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_DP_SST, &edid_dp0, RDNA4_FRL_NONE));
    rdna4_dcn4_hotplug(&dev.dcn, 1u, true, false);
    const uint32_t hpd1 = rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4hpd::hpd_status_reg(1u));
    CHECK(rdna4hpd::hpd_sense_connected(hpd1));
    CHECK(rdna4hpd::hpd_should_reset_gamma(true, true, false, false));
    rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4hpd::hpd_control_reg(1u), rdna4hpd::kHpdIntAckMask);
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);

    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 2u, RDNA4_PORT_DP_SST, &edid_port, RDNA4_FRL_NONE));
    rdna4_dcn4_set_link_trained(&dev.dcn, 2u, true, 0x14u, 4u);

    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 3u, RDNA4_PORT_HDMI_FRL, &edid_frl, RDNA4_FRL_4X10));
    rdna4_frl_rate_t frl_got = RDNA4_FRL_NONE;
    CHECK(rdna4_dcn4_hdmi_train_frl(&dev.dcn, 3u, RDNA4_FRL_4X12, &frl_got) && frl_got == RDNA4_FRL_4X10);

    /* Balanced 4-pipe CRB/DET budget: COMPBUF=5 + 4 + 4 + 4 + 4 = 21 <= 21 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BAu, 5u));
    for (uint32_t p = 0u; p < 4u; ++p) {
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BBu + p, 4u));
    }
    enable_pipe_scanout(&dev, 1u, 1u, RDNA4_VRAM_MC_BASE + 0x08000000ULL, 2560u, RDNA4_PIXFMT_RGBA16F, 1690u);
    enable_pipe_scanout(&dev, 2u, 2u, RDNA4_VRAM_MC_BASE + 0x0C000000ULL, 1088u, RDNA4_PIXFMT_ARGB8888, 1965u);
    enable_pipe_scanout(&dev, 3u, 3u, RDNA4_VRAM_MC_BASE + 0x10000000ULL, 3840u, RDNA4_PIXFMT_ARGB2101010, 2312u);
    rdna4_emu_tick_frame(&dev);
    CHECK(dev.traps.total_recorded == 0u);

    /* Storm B: 60<->240Hz primary modeset storm (20 toggles) during active secondary flips! */
    for (uint32_t iter = 0u; iter < 20u; ++iter) {
        const uint32_t vtot_primary = (iter & 1u) ? 1690u : 2250u;
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B89u, 1u)); /* OTG0 lock */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B2Fu, vtot_primary - 1u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B89u, 0u)); /* OTG0 unlock */

        /* Active secondary flips on pipe 1 (ping-pong buffers A/B) */
        const uint64_t sec_fb = RDNA4_VRAM_MC_BASE + ((iter & 1u) ? 0x08000000ULL : 0x09000000ULL);
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Au + 0x00DCu, static_cast<uint32_t>(sec_fb)));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Bu + 0x00DCu, static_cast<uint32_t>(sec_fb >> 32)));
        rdna4_emu_tick_frame(&dev);
        CHECK(dev.dcn.pipes[1].earliest_inuse_addr == sec_fb);
    }
    CHECK(dev.dcn.pipes[1].flip_count >= 20u);
    CHECK(dev.traps.total_recorded == 0u);

    /* Storm C: Primary unplug -> different-EDID replug + DPMS + S3 D3cold/D0 loop (3 cycles) */
    for (uint32_t cyc = 0u; cyc < 3u; ++cyc) {
        /* Unplug primary, disable stream cleanly, replug different EDID */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u, 0u));
        rdna4_dcn4_hotplug(&dev.dcn, 0u, false, false);
        CHECK(!rdna4hpd::hpd_sense_connected(rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4hpd::hpd_status_reg(0u))));

        const auto next_edid = (cyc & 1u) ? preset_5k60_8block_eeodb() : preset_2560x1600_240_hdr10();
        CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &next_edid, RDNA4_FRL_NONE));
        rdna4_dcn4_hotplug(&dev.dcn, 0u, true, false);
        rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4hpd::hpd_control_reg(0u), rdna4hpd::kHpdIntAckMask);

        /* Full S3 D3cold -> D0 with VRAM poison + cold re-bringup */
        rdna4_emu_s3_enter_d3cold(&dev, true, 0xDEADBEEFu);
        rdna4_emu_s3_resume_d0(&dev);
        rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);
        enable_pipe_scanout(&dev, 0u, 0u, RDNA4_VRAM_MC_BASE + 0x04000000ULL,
                            next_edid.width, RDNA4_PIXFMT_ARGB2101010, next_edid.height + 90u);
        rdna4_emu_tick_frame(&dev);
    }
    CHECK(dev.s3_cycle_count == 3u);
    CHECK(dev.traps.total_recorded == 0u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 7: Negative & Positive Verification of ALL 8 Built-in DCN 4.01 Hardware Invariant Traps ---- */
void test_all_dcn4_hardware_invariant_traps() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, nullptr));

    const auto edid = preset_2560x1600_240_hdr10();
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &edid, RDNA4_FRL_NONE));
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_DP_SST, &edid, RDNA4_FRL_NONE));

    /* Trap 1: Power-gated DOMAIN1 MMIO read/write (fatal bus-hang trap) */
    CHECK(rdna4_dcn4_read_seg(&dev.dcn, 2u, 0x05F4u + 0x00DCu) == 0xFFFFFFFFu);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_POWER_GATED_MMIO) == 1u);
    /* Also power-gated DSC0 (DOMAIN16) */
    CHECK(rdna4_dcn4_read_seg(&dev.dcn, 2u, 0x3000u) == 0xFFFFFFFFu);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_POWER_GATED_MMIO) == 2u);
    /* Positive: power ON DOMAIN1 -> access succeeds with no new trap */
    power_on_pipe(&dev, 1u);
    CHECK(rdna4_dcn4_read_seg(&dev.dcn, 2u, 0x05F4u + 0x00DCu) != 0xFFFFFFFFu);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_POWER_GATED_MMIO) == 2u);

    /* Trap 2: Hazard register ODM_MEM_PWR_CTRL2 (0x52ef) */
    CHECK(rdna4_dcn4_read_seg(&dev.dcn, 2u, RDNA4_DCN_SEG2_HAZARD_OFF) == 0xFFFFFFFFu);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HAZARD_REG) == 1u);

    /* Trap 3: 4-pipe DET + COMPBUF sum > 21 segments */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BAu, 5u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BBu, 6u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BCu, 6u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BDu, 6u)); /* 5+6+6+6 = 23 > 21! */
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_DET_BUDGET_OVERFLOW) == 1u);
    CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, 0x04BAu) & 0x80000000u) != 0u);
    /* Restore legal DET budget (5+4+4+4 = 17 <= 21) */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BBu, 4u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BCu, 4u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BDu, 4u));
    CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, 0x04BAu) & 0x80000000u) == 0u);

    /* Trap 4: Stream enable on untrained link */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u, 1u)); /* Port 0 untrained! */
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_UNTRAINED_STREAM_EN) == 1u);
    /* Train both links -> enabling stream stays silent */
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x2122u, 1u));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_UNTRAINED_STREAM_EN) == 1u);

    /* Trap 5: Cross-head HUBP surface address/pitch aliasing across non-ODM heads 0 & 1 */
    const uint64_t colliding_fb = RDNA4_VRAM_MC_BASE + 0x06000000ULL;
    enable_pipe_scanout(&dev, 0u, 0u, colliding_fb, 2560u, RDNA4_PIXFMT_ARGB8888, 1690u);
    enable_pipe_scanout(&dev, 1u, 1u, colliding_fb, 3840u, RDNA4_PIXFMT_ARGB8888, 2250u);
    rdna4_emu_tick_frame(&dev);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HUBP_ALIASING) >= 1u);
    /* Fix head 1 to disjoint framebuffer */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Au + 0x00DCu,
                               static_cast<uint32_t>(RDNA4_VRAM_MC_BASE + 0x0B000000ULL)));
    const uint32_t alias_before = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HUBP_ALIASING);
    rdna4_emu_tick_frame(&dev);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_HUBP_ALIASING) == alias_before);

    /* Trap 6: Leaked OTG_MASTER_UPDATE_LOCK & SURFACE_UPDATE_LOCK across frame ticks */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B89u, 1u)); /* OTG0 master lock leaked */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x0613u + 0x00DCu, 1u)); /* HUBP1 surface lock leaked */
    rdna4_emu_tick_frame(&dev);
    rdna4_emu_tick_frame(&dev);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_LOCK_LEAK) >= 2u);
    /* Release both locks */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B89u, 0u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x0613u + 0x00DCu, 0u));

    /* Trap 7: Simultaneous FAMS2 v2.1 + hardware VRR conflict */
    CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, true, 0x1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4vrr::kSeg2Otg0VTotalControl,
                               rdna4vrr::kOtgVTotalMinSel | rdna4vrr::kOtgVTotalMaxSel));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_VRR_CONFLICT) >= 1u);
    /* Disarm FAMS2 cleanly -> VRR stays silent on next tick */
    CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, false, 0u));
    const uint32_t fams_before = rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_VRR_CONFLICT);
    rdna4_emu_tick_frame(&dev);
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_VRR_CONFLICT) == fams_before);

    /* Trap 8: MPCC_OGAM write into currently active scanning LUT bank */
    const uint32_t ogam0 = DCN41_MPCC_OGAM0_BASE_OFF;
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_CONTROL, 2u)); /* RAMA live */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_LUT_CONTROL, 0x07u)); /* host_sel=RAMA! */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 3u, ogam0 + DCN41_MPCC_OGAM_REL_LUT_DATA, 0x1F000u));
    CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_OGAM_ACTIVE_BANK_WRITE) == 1u);

    /* Gate pipe 1 back down cleanly */
    power_gate_pipe(&dev, 1u);
    rdna4_emu_destroy(&dev);
}

/* ---- Test 8: Live Integration of Garnet's real dcn_secondary_plane_pure.h,
 * dcn_vrr_pure.h, dcn_hdmi_modeset_pure.h, and dcn_odm_mst_pure.h against rdna4_dcn4 ---- */
uint32_t cb_plane_rd_seg(void *cookie, uint32_t segIdx, uint32_t off) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_read_seg(&dev->dcn, segIdx, off);
}
bool cb_plane_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
    auto *dev = static_cast<rdna4_emu_device_t *>(cookie);
    return rdna4_dcn4_write_seg(&dev->dcn, segIdx, off, val);
}

void test_garnet_pure_secplane_vrr_hdmi_odm_integration() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, nullptr));

    /* Attach primary DP (Port 0) and secondary HDMI TMDS (Port 1) */
    const auto edid_p0 = preset_2560x1600_240_hdr10();
    const auto edid_p1 = preset_4k60_tmds();
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &edid_p0, RDNA4_FRL_NONE));
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_HDMI_TMDS, &edid_p1, RDNA4_FRL_NONE));
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);
    CHECK(rdna4_dcn4_scdc_write(&dev.dcn, 1u, 0x20u, 0x03u));

    /* Light primary pipe 0 */
    enable_pipe_scanout(&dev, 0u, 0u, RDNA4_VRAM_MC_BASE + 0x02000000ULL,
                        2560u, RDNA4_PIXFMT_ARGB8888, 1690u);
    /* Enable OTG1 timing + DET1=3 segments prior to secondary plane bringup */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BCu, 3u)); /* DET1=3 */
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 0x80u, 1u)); /* OTG1 MASTER_EN */

    rdna4secplane::PlaneHw phw {};
    phw.cookie = &dev;
    phw.rdSeg = cb_plane_rd_seg;
    phw.wrSeg = cb_plane_wr_seg;
    phw.delayUs = cb_delay_us;

    rdna4secplane::BringupConfig cfg {};
    cfg.pipe = 1u;
    cfg.otg = 1u;
    cfg.primaryPipe = 0u;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.pitchPx = rdna4secplane::aligned_pitch_px(1920u);
    cfg.hTotal = 2200u;
    cfg.vTotal = 1125u;
    cfg.hBlankStart = 2008u;
    cfg.hBlankEnd = 88u;
    cfg.vBlankStart = 1084u;
    cfg.vBlankEnd = 41u;
    cfg.pixelClockKhz = 148500u;
    cfg.plannedDetSegs = 3u;
    cfg.buffers.vramMcBase = RDNA4_VRAM_MC_BASE;
    cfg.buffers.bar0LimitBytes = dev.pci.bar0_active_size;
    cfg.buffers.frameBytes = static_cast<uint64_t>(cfg.pitchPx) * 4ULL * cfg.height;
    cfg.buffers.primaryMc = RDNA4_VRAM_MC_BASE + 0x02000000ULL;
    cfg.buffers.primaryBytes = 2560ULL * 4ULL * 1600ULL;
    cfg.buffers.mcA = RDNA4_VRAM_MC_BASE + 0x06000000ULL;
    cfg.buffers.mcB = RDNA4_VRAM_MC_BASE + 0x08000000ULL;

    /* Execute Garnet's real secondary plane bringup, live flip, and fail-closed rollback! */
    const auto br = rdna4secplane::bringup_secondary_plane(phw, cfg);
    CHECK(br.status == rdna4secplane::Status::Ok);
    CHECK(br.observedEarliestMc == cfg.buffers.mcA);
    CHECK(br.observedDetCur == 3u);
    CHECK(rdna4secplane::flip_secondary_plane(phw, 1u, cfg.buffers.mcB));
    rdna4_emu_tick_frame(&dev);
    CHECK(dev.dcn.pipes[1].earliest_inuse_addr == cfg.buffers.mcB);
    const auto rb = rdna4secplane::rollback_secondary_plane(phw, 1u, 1u, cfg.width, cfg.height);
    CHECK(rb.drainedOk && rb.mpccIdle);

    /* Execute Garnet's real VRR EDID parser & timing bounds calculator on generated EDID */
    rdna4vrr::VrrCaps vcaps {};
    CHECK(rdna4vrr::parseEdidVrrCaps(dev.dcn.ports[0].edid, dev.dcn.ports[0].edid_len,
                                     &vcaps, true, true, true));
    CHECK(vcaps.supported && vcaps.vMinHz == 48u && vcaps.vMaxHz == 240u);
    const auto t240 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1600u, 240u);
    const auto vbounds = rdna4vrr::computeVrrTimingBounds(t240, vcaps);
    CHECK(vbounds.valid && vbounds.lfcEligible && vbounds.vTotalMax > vbounds.vTotalMin);

    /* Execute Garnet's real HDMI 2.0/2.1 mode planner (4K60 TMDS vs 4K160 FRL) */
    rdna4hdmiauto::HdmiSinkCaps hcaps {};
    hcaps.valid = true;
    hcaps.isHdmi = true;
    hcaps.hasHfVsdb = true;
    hcaps.scdcPresent = true;
    hcaps.maxTmdsClockKhz = 600000u;
    hcaps.maxFrlRateCode = 6u; /* 4x12 = 48 Gbps */
    rdna4hdmiauto::ScdcProbe scdc_probe {};
    scdc_probe.attempted = true;
    scdc_probe.readable = true;
    scdc_probe.sinkVersion = 1u;

    const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
    const auto p_tmds = rdna4hdmi::plan_hdmi_mode(t4k60, hcaps, scdc_probe, 8u, false, false, 0u);
    CHECK(p_tmds.status == rdna4hdmi::HdmiPlanStatus::Ok && p_tmds.transport == rdna4hdmi::HdmiTransport::HdmiTmds);
    const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u);
    const auto p_frl = rdna4hdmi::plan_hdmi_mode(t4k160, hcaps, scdc_probe, 10u, true, true, 128u);
    CHECK(p_frl.status == rdna4hdmi::HdmiPlanStatus::Ok && p_frl.transport == rdna4hdmi::HdmiTransport::HdmiFrl);

    /* Execute Garnet's real 2:1 ODM combine register encoder & MSTM cap decoder */
    const auto odm_regs = rdna4multi::compute_odm_combine_regs(0u, 0u, 1u, 5120u, 1440u, true);
    CHECK(odm_regs.otgHTimingCntl == rdna4multi::kOtgHDivMode2Px);
    const auto mstm = rdna4multi::mst::parse_mstm_cap(0x01u);
    CHECK(mstm.mstCapable);

    CHECK(dev.traps.total_recorded == 0u);
    rdna4_emu_destroy(&dev);
}

/* ---- Test 9: DP Unplug -> HDMI HPD Pulse -> DP Replug (Zero DIG2 Hijack / Zero DET2 Clobber) ---- */
void test_dp_unplug_replug_preserves_hdmi_dig_and_crb() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, nullptr));

    const auto edid_dp = preset_2560x1600_240_hdr10();
    const auto edid_hdmi = preset_4k60_tmds();
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_DP_SST, &edid_dp, RDNA4_FRL_NONE));
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 2u, RDNA4_PORT_HDMI_TMDS, &edid_hdmi, RDNA4_FRL_NONE));

    /* Initial dual-display steady state:
     *   Primary DP on OTG0 / DIG1 / HPD1 (DET0=6, OTG0_PIXEL_RATE_CNTL=0x00091090)
     *   Secondary HDMI on OTG2 / DIG2 / HPD2 (DET2=13, DIG2_DIG_FE_CNTL=0x00000122, COMPBUF=1) */
    power_on_pipe(&dev, 0u);
    power_on_pipe(&dev, 2u);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4det::kSeg2CompbufCtrl, 1u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4det::kSeg2Det0Ctrl + 0u, 6u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4det::kSeg2Det0Ctrl + 2u, 13u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + 0u, 0x00091090u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4modeset::kSeg2Dig0FeCntl + 1u * rdna4modeset::kSeg2DigStride, 0x00000000u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4modeset::kSeg2Dig0FeCntl + 2u * rdna4modeset::kSeg2DigStride, 0x00000122u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4modeset::kSeg2Dig0StreamMap + 2u, 2u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4modeset::kSeg2OptcDataSrcSel + 0u * rdna4modeset::kSeg2OdmStride, 0xFFF00000u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4modeset::kSeg2OptcDataSrcSel + 2u * rdna4modeset::kSeg2OdmStride, 0xFFF20000u));
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);
    rdna4_dcn4_set_link_trained(&dev.dcn, 2u, true, 0x14u, 4u);
    enable_pipe_scanout(&dev, 0u, 1u, RDNA4_VRAM_MC_BASE + 0x04000000ULL, 2560u, RDNA4_PIXFMT_ARGB8888, 1690u);
    enable_pipe_scanout(&dev, 2u, 2u, RDNA4_VRAM_MC_BASE + 0x08000000ULL, 3840u, RDNA4_PIXFMT_ARGB8888, 2250u);
    rdna4_emu_tick_frame(&dev);

    /* AtomBIOS 2-port topology matching DP(DIG1/HPD1) + HDMI(DIG2/HPD2) */
    rdna4atom::DisplayTopology topo {};
    topo.valid = true;
    topo.count = 2u;
    topo.connectors[0].kind = rdna4atom::ConnectorKind::DisplayPort;
    topo.connectors[0].dig = 1u; topo.connectors[0].phy = 1u;
    topo.connectors[0].hpdIndex = 1u; topo.connectors[0].ddcLine = 1u;
    topo.connectors[1].kind = rdna4atom::ConnectorKind::Hdmi;
    topo.connectors[1].dig = 2u; topo.connectors[1].phy = 2u;
    topo.connectors[1].hpdIndex = 2u; topo.connectors[1].ddcLine = 2u;

    const uint32_t secHpdMask = 1u << 2u;
    const uint32_t secDigMask = 1u << 2u;
    const uint32_t secLinkMask = 1u << 2u;
    const uint32_t secOtgMask = 1u << 2u;

    /* 1. Unplug primary DP (HPD1 low) while secondary HDMI (OTG2/DIG2/HPD2) stays active */
    rdna4_dcn4_hotplug(&dev.dcn, 1u, false, false);
    CHECK(!rdna4hpd::hpd_sense_connected(rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4hpd::hpd_status_reg(1u))));

    /* 2. Secondary HDMI emits rising HPD2 pulse while primary DP is disconnected:
     *    primary must NEVER adopt HPD2 (owned by secHpdMask) and primary cold-route planner
     *    must exclude DIG2/HPD2/LINK2/OTG2 even if preferredHpd == 2. */
    rdna4_dcn4_hotplug(&dev.dcn, 2u, true, false);
    const bool primaryMayAdoptHpd2 = ((secHpdMask & (1u << 2u)) == 0u);
    CHECK(!primaryMayAdoptHpd2);
    rdna4hdmiauto::SecondaryRoute priRoutes[rdna4det::kNumPipes] {};
    const uint32_t nPri = rdna4hdmiauto::build_primary_cold_routes_from_topology(
        &topo, priRoutes, /*preferredHpd=*/2u, secHpdMask, secDigMask, secLinkMask, secOtgMask);
    CHECK(nPri == 1u && priRoutes[0].isDp && priRoutes[0].dig == 1u &&
          priRoutes[0].hpd == 1u && priRoutes[0].otg == 0u);

    /* HDMI DIG2_DIG_FE_CNTL stays locked to OTG2 (bits [2:0] == 2) and HDMI flips keep ticking */
    const uint32_t dig2FeOff = rdna4modeset::kSeg2Dig0FeCntl + 2u * rdna4modeset::kSeg2DigStride;
    CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, dig2FeOff) & 7u) == 2u);
    rdna4_emu_tick_frame(&dev);
    CHECK(dev.dcn.pipes[2].earliest_inuse_addr == RDNA4_VRAM_MC_BASE + 0x08000000ULL);

    /* 3. Replug primary DP (HPD1 high): primary cold CRB plan must preserve active sibling DET2=13
     *    instead of zeroing DET2 via plan_single_pipe_crb(0, 4, 17). */
    rdna4_dcn4_hotplug(&dev.dcn, 1u, true, false);
    CHECK(rdna4hpd::hpd_sense_connected(rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4hpd::hpd_status_reg(1u))));
    const rdna4det::Hw dhw = make_det_hw(&dev);
    const rdna4det::CrbPlan coldCrb =
        rdna4hdmiauto::plan_primary_cold_crb_preserving_siblings(dhw, /*primaryPipe=*/0u, 4u);
    CHECK(coldCrb.status == rdna4det::kOk);
    CHECK(coldCrb.compbufSegs == 1u && coldCrb.detSegs[2] == 13u && coldCrb.detSegs[0] == 7u);
    CHECK(rdna4det::program_multi_pipe_det(dhw, coldCrb, 50000u) == rdna4det::kOk);

    /* Re-enable primary DP 2560x1600 on OTG0/DIG1 and confirm both heads run cleanly with 0 traps */
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + 0u, 0x00091090u));
    enable_pipe_scanout(&dev, 0u, 1u, RDNA4_VRAM_MC_BASE + 0x04000000ULL, 2560u, RDNA4_PIXFMT_ARGB8888, 1690u);
    rdna4_emu_tick_frame(&dev);

    CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, dig2FeOff) & 7u) == 2u);
    CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4det::kSeg2Det0Ctrl + 2u) & rdna4det::kDetSizeMask) == 13u);
    CHECK((rdna4_dcn4_read_seg(&dev.dcn, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + 0u) & 0x1090u) == 0x1090u);
    CHECK(dev.dcn.pipes[0].earliest_inuse_addr == RDNA4_VRAM_MC_BASE + 0x04000000ULL);
    CHECK(dev.dcn.pipes[2].earliest_inuse_addr == RDNA4_VRAM_MC_BASE + 0x08000000ULL);
    CHECK(dev.traps.total_recorded == 0u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 10: HDMI 2.1 FRL Transient SCDC NACK Recovery (FltReady/FltUpdate/FrlStart) + TMDS Fallback Retry ---- */
void test_hdmi_frl_transient_scdc_nack_and_tmds_fallback() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI44_FULL_BAR, nullptr));

    const auto edid_frl = preset_4k160_frl_dsc();
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 2u, RDNA4_PORT_HDMI_FRL, &edid_frl, RDNA4_FRL_4X10));

    struct EmuScdcFrlCtx {
        rdna4_emu_device_t *dev { nullptr };
        uint64_t nowUs { 0ULL };
        uint32_t fltReadyNacks { 0u };
        uint32_t fltUpdateStep1GoodPollsBeforeNack { 0u };
        uint32_t fltUpdateStep1Nacks { 0u };
        uint32_t frlStartNacks { 0u };
        uint32_t tmdsCfgWriteNacks { 0u };
        uint8_t  cfg1 { 0u };
        uint8_t  step { 0u };
        uint8_t  lastPhyAction { 0xFFu };
        uint32_t ltpProgCalls { 0u };
    };

    auto makeFrlHw = [](EmuScdcFrlCtx *ctx) -> rdna4hdmi::HdmiHw {
        rdna4hdmi::HdmiHw h {};
        h.cookie = ctx;
        h.nowUs = [](void *c) -> uint64_t {
            return static_cast<EmuScdcFrlCtx *>(c)->nowUs;
        };
        h.delayUs = [](void *c, uint32_t us) {
            static_cast<EmuScdcFrlCtx *>(c)->nowUs += us;
        };
        h.scdcRead = [](void *c, uint32_t ddcLine, uint8_t off, uint8_t *dst, uint32_t len) -> bool {
            auto *s = static_cast<EmuScdcFrlCtx *>(c);
            if (off == rdna4hdmi::kScdcStatusFlags0 && s->fltReadyNacks > 0u) {
                --s->fltReadyNacks;
                return false;
            }
            if (off == rdna4hdmi::kScdcUpdateFlags0 && s->cfg1 != 0u) {
                if (s->step == 1u) {
                    if (s->fltUpdateStep1GoodPollsBeforeNack > 0u) {
                        --s->fltUpdateStep1GoodPollsBeforeNack;
                        dst[0] = 0x03u; // Status_Update | CED_Update without FLT_UPDATE
                        return true;
                    }
                    if (s->fltUpdateStep1Nacks > 0u) {
                        --s->fltUpdateStep1Nacks;
                        return false;
                    }
                } else if (s->step >= 2u && s->frlStartNacks > 0u) {
                    --s->frlStartNacks;
                    return false;
                }
            }
            for (uint32_t i = 0u; i < len; ++i) {
                const uint8_t a = static_cast<uint8_t>(off + i);
                if (a == rdna4hdmi::kScdcStatusFlags0) {
                    dst[i] = rdna4hdmi::kScdcStatFltReady;
                } else if (a == rdna4hdmi::kScdcUpdateFlags0) {
                    if (s->cfg1 == 0u) dst[i] = 0u;
                    else dst[i] = (s->step < 2u) ? rdna4hdmi::kScdcUpdFltUpdate : rdna4hdmi::kScdcUpdFrlStart;
                } else if (a == rdna4hdmi::kScdcStatusFlags1) {
                    dst[i] = (s->step == 0u) ? 0x65u : 0x00u; // step 0: LTP5/6, step 1: pass
                } else if (a == rdna4hdmi::kScdcStatusFlags2) {
                    dst[i] = (s->step == 0u) ? 0x87u : 0x00u; // step 0: LTP7/8, step 1: pass
                } else {
                    uint8_t v = 0u;
                    (void)rdna4_dcn4_scdc_read(&s->dev->dcn, ddcLine, a, &v);
                    dst[i] = v;
                }
            }
            return true;
        };
        h.scdcWrite = [](void *c, uint32_t ddcLine, uint8_t off, const uint8_t *src, uint32_t len) -> bool {
            auto *s = static_cast<EmuScdcFrlCtx *>(c);
            if (off == rdna4hdmi::kScdcTmdsConfig && s->tmdsCfgWriteNacks > 0u) {
                --s->tmdsCfgWriteNacks;
                return false;
            }
            for (uint32_t i = 0u; i < len; ++i) {
                const uint8_t a = static_cast<uint8_t>(off + i);
                if (a == rdna4hdmi::kScdcConfig1) {
                    s->cfg1 = src[i];
                } else if (a == rdna4hdmi::kScdcUpdateFlags0 &&
                           (src[i] & rdna4hdmi::kScdcUpdFltUpdate) != 0u && s->cfg1 != 0u) {
                    ++s->step;
                }
                CHECK(rdna4_dcn4_scdc_write(&s->dev->dcn, ddcLine, a, src[i]));
            }
            return true;
        };
        h.frlPhyOp = [](void *c, uint32_t action, uint8_t, uint8_t, const uint8_t *) -> bool {
            auto *s = static_cast<EmuScdcFrlCtx *>(c);
            s->lastPhyAction = static_cast<uint8_t>(action);
            if (action == 2u) ++s->ltpProgCalls;
            return true;
        };
        return h;
    };

    /* (a) Recover cleanly from transient SCDC NACK bursts across ALL 3 FRL poll stages */
    {
        EmuScdcFrlCtx ctx {};
        ctx.dev = &dev;
        ctx.fltReadyNacks = 4u;                   // 20 ms NACK burst in FltReadyPoll
        ctx.fltUpdateStep1GoodPollsBeforeNack = 1u;
        ctx.fltUpdateStep1Nacks = 8u;             // 40 ms NACK burst in FltUpdatePoll after upd0=0x03
        ctx.frlStartNacks = 6u;                   // 30 ms NACK burst in FrlStartPoll
        const auto tr = rdna4hdmi::train_hdmi_frl_link(
            makeFrlHw(&ctx), 2u, rdna4hdmi::FrlRate::R4x10, rdna4hdmi::FrlRate::R4x6);
        CHECK(tr.status == rdna4hdmi::FrlTrainStatus::Ok);
        CHECK(tr.trainedRate == rdna4hdmi::FrlRate::R4x10 && tr.iterations == 2u);
        CHECK(ctx.fltReadyNacks == 0u && ctx.fltUpdateStep1Nacks == 0u && ctx.frlStartNacks == 0u);
        CHECK(ctx.ltpProgCalls == 1u && ctx.nowUs >= 90000ULL);
    }

    /* (b) Persistent all-NACK across entire 200 ms FltUpdatePoll fails closed with ScdcIoError,
     *     then clean fallback to 4K60 TMDS succeeds across a transient SCDC 0x20 write NACK burst */
    {
        EmuScdcFrlCtx ctx {};
        ctx.dev = &dev;
        ctx.fltUpdateStep1Nacks = 100u; // exceeds 200 ms T_FLT window
        ctx.tmdsCfgWriteNacks = 6u;     // post-FRL sink MCU NACK burst on TMDS SCDC 0x20
        const rdna4hdmi::HdmiHw h = makeFrlHw(&ctx);
        const auto tr = rdna4hdmi::train_hdmi_frl_link(
            h, 2u, rdna4hdmi::FrlRate::R4x10, rdna4hdmi::FrlRate::R4x6);
        CHECK(tr.status == rdna4hdmi::FrlTrainStatus::ScdcIoError);
        CHECK(tr.diag.stage == rdna4hdmi::FrlTrainStage::FltUpdatePoll);
        CHECK(ctx.cfg1 == 0u && ctx.lastPhyAction == 0u);

        rdna4hdmiauto::HdmiSinkCaps hcaps {};
        hcaps.valid = true;
        hcaps.isHdmi = true;
        hcaps.hasHfVsdb = true;
        hcaps.scdcPresent = true;
        hcaps.maxTmdsClockKhz = 600000u;
        hcaps.maxFrlRateCode = 5u;
        rdna4hdmiauto::ScdcProbe scdcOk {};
        scdcOk.attempted = true;
        scdcOk.readable = true;
        scdcOk.sinkVersion = 1u;

        const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
        const auto basePlan = rdna4hdmi::plan_hdmi_mode(t4k60, hcaps, scdcOk, 10u, false, true, 0u);
        CHECK(basePlan.status == rdna4hdmi::HdmiPlanStatus::Ok &&
              basePlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
        const auto fbPlan = rdna4hdmi::plan_hdmi_frl_fallback_mode(t4k60, hcaps, scdcOk, basePlan, false, false, true);
        CHECK(fbPlan.status == rdna4hdmi::HdmiPlanStatus::Ok &&
              fbPlan.transport == rdna4hdmi::HdmiTransport::HdmiTmds &&
              fbPlan.scdcTmdsConfig == (rdna4hdmi::kScdcTmdsScrambleEn | rdna4hdmi::kScdcTmdsBitClkRatio40));

        /* Bounded SCDC 0x20 TMDS retry across 6 transient sink NACKs */
        bool tmdsCfgWritten = false;
        const uint8_t cfg20 = fbPlan.scdcTmdsConfig;
        for (uint32_t attempt = 0u; attempt < 12u; ++attempt) {
            if (h.scdcWrite(h.cookie, 2u, rdna4hdmi::kScdcTmdsConfig, &cfg20, 1u)) {
                tmdsCfgWritten = true;
                break;
            }
            h.delayUs(h.cookie, rdna4hdmi::kFrlPollNackBackoffUs);
        }
        CHECK(tmdsCfgWritten && ctx.tmdsCfgWriteNacks == 0u);
        uint8_t readback20 = 0u;
        CHECK(rdna4_dcn4_scdc_read(&dev.dcn, 2u, rdna4hdmi::kScdcTmdsConfig, &readback20));
        CHECK(readback20 == 0x03u &&
              dev.dcn.ports[2].scdc.tmds_scrambling_en &&
              dev.dcn.ports[2].scdc.tmds_clk_ratio_40);
    }

    CHECK(dev.traps.total_recorded == 0u);
    rdna4_emu_destroy(&dev);
}

/* ---- Test 11: 3-Display Mixed-Spec Stress (DP 240Hz HDR10 + HDMI 2.1 4K160 FRL/DSC + 3rd SDR) ---- */
void test_three_display_mixed_spec_crb_storm_and_non_hijack() {
    rdna4_emu_device_t dev;
    CHECK(rdna4_emu_init(&dev, RDNA4_SKU_NAVI48_16G_FULL_BAR, nullptr));

    const auto edid_dp240 = preset_2560x1600_240_hdr10();
    const auto edid_hdmi_frl = preset_4k160_frl_dsc();
    const auto edid_sdr = preset_1080p_portrait();

    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &edid_dp240, RDNA4_FRL_NONE));
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_HDMI_FRL, &edid_hdmi_frl, RDNA4_FRL_4X10));
    CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 2u, RDNA4_PORT_DP_SST, &edid_sdr, RDNA4_FRL_NONE));

    /* Enforce DCN 4.01 single HDMI FRL encoder budget across simultaneous heads */
    rdna4atom::FrlEncoderBudget frlBudget {};
    CHECK(rdna4hdmiauto::allow_secondary_hdmi_frl(frlBudget, false, 0u, 1u, true));
    CHECK(!rdna4hdmiauto::allow_secondary_hdmi_frl(frlBudget, false, 0u, 2u, true));

    /* Train all 3 heterogeneous links */
    rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);
    rdna4_frl_rate_t frlGot = RDNA4_FRL_NONE;
    CHECK(rdna4_dcn4_hdmi_train_frl(&dev.dcn, 1u, RDNA4_FRL_4X12, &frlGot) && frlGot == RDNA4_FRL_4X10);
    rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0x1Eu, 4u);
    rdna4_dcn4_set_link_trained(&dev.dcn, 2u, true, 0x0Au, 2u);

    /* Power on pipes 0, 1, 2 and program exact 21-segment CRB: COMPBUF=2 + DET0=6 + DET1=7 + DET2=6 */
    for (uint32_t p = 0u; p < 3u; ++p) power_on_pipe(&dev, p);
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4det::kSeg2CompbufCtrl, 2u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4det::kSeg2Det0Ctrl + 0u, 6u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4det::kSeg2Det0Ctrl + 1u, 7u));
    CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4det::kSeg2Det0Ctrl + 2u, 6u));

    /* Program DIG/OPTC/OTG routing for all 3 heads */
    for (uint32_t p = 0u; p < 3u; ++p) {
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + p * 4u, 0x00091090u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4modeset::kSeg2Dig0FeCntl + p * rdna4modeset::kSeg2DigStride, 0x00000120u | p));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4modeset::kSeg2Dig0StreamMap + p, p));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4modeset::kSeg2OptcDataSrcSel + p * rdna4modeset::kSeg2OdmStride, 0xFFF00000u | (p << 16)));
    }

    const uint64_t fb0 = RDNA4_VRAM_MC_BASE + 0x04000000ULL;
    const uint64_t fb1a = RDNA4_VRAM_MC_BASE + 0x08000000ULL;
    const uint64_t fb1b = RDNA4_VRAM_MC_BASE + 0x0A000000ULL;
    const uint64_t fb2a = RDNA4_VRAM_MC_BASE + 0x0C000000ULL;
    const uint64_t fb2b = RDNA4_VRAM_MC_BASE + 0x0D000000ULL;
    enable_pipe_scanout(&dev, 0u, 0u, fb0, 2560u, RDNA4_PIXFMT_ARGB2101010, 1690u);
    enable_pipe_scanout(&dev, 1u, 1u, fb1a, 3840u, RDNA4_PIXFMT_RGBA16F, 2312u);
    enable_pipe_scanout(&dev, 2u, 2u, fb2a, 1088u, RDNA4_PIXFMT_ARGB8888, 1965u);
    rdna4_emu_tick_frame(&dev);
    CHECK(dev.traps.total_recorded == 0u);

    /* 3-port AtomBIOS topology: Port 0 DP, Port 1 HDMI 2.1 FRL, Port 2 DP SDR */
    rdna4atom::DisplayTopology topo {};
    topo.valid = true;
    topo.count = 3u;
    topo.connectors[0].kind = rdna4atom::ConnectorKind::DisplayPort;
    topo.connectors[0].dig = 0u; topo.connectors[0].phy = 0u; topo.connectors[0].hpdIndex = 0u; topo.connectors[0].ddcLine = 0u;
    topo.connectors[1].kind = rdna4atom::ConnectorKind::Hdmi;
    topo.connectors[1].dig = 1u; topo.connectors[1].phy = 1u; topo.connectors[1].hpdIndex = 1u; topo.connectors[1].ddcLine = 1u;
    topo.connectors[2].kind = rdna4atom::ConnectorKind::DisplayPort;
    topo.connectors[2].dig = 2u; topo.connectors[2].phy = 2u; topo.connectors[2].hpdIndex = 2u; topo.connectors[2].ddcLine = 2u;

    const uint32_t secHpdMask  = (1u << 1u) | (1u << 2u);
    const uint32_t secDigMask  = (1u << 1u) | (1u << 2u);
    const uint32_t secLinkMask = (1u << 1u) | (1u << 2u);
    const uint32_t secOtgMask  = (1u << 1u) | (1u << 2u);
    const rdna4det::Hw dhw = make_det_hw(&dev);

    /* 10-cycle primary DP hotplug storm while both secondary heads stay live and flipping */
    for (uint32_t cyc = 0u; cyc < 10u; ++cyc) {
        /* Unplug primary DP */
        rdna4_dcn4_hotplug(&dev.dcn, 0u, false, false);
        CHECK(!rdna4hpd::hpd_sense_connected(rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4hpd::hpd_status_reg(0u))));

        /* Spurious HPD pulses on secondary HDMI FRL (HPD1) and 3rd SDR display (HPD2) */
        const uint32_t spuriousHpd = (cyc & 1u) ? 2u : 1u;
        rdna4_dcn4_hotplug(&dev.dcn, spuriousHpd, true, false);
        CHECK((secHpdMask & (1u << spuriousHpd)) != 0u);

        rdna4hdmiauto::SecondaryRoute priRoutes[rdna4det::kNumPipes] {};
        const uint32_t nPri = rdna4hdmiauto::build_primary_cold_routes_from_topology(
            &topo, priRoutes, spuriousHpd, secHpdMask, secDigMask, secLinkMask, secOtgMask);
        CHECK(nPri == 1u && priRoutes[0].isDp && priRoutes[0].dig == 0u &&
              priRoutes[0].hpd == 0u && priRoutes[0].otg == 0u);

        /* Both secondary heads keep flipping frames undisturbed during primary disconnect */
        const uint64_t next1 = (cyc & 1u) ? fb1b : fb1a;
        const uint64_t next2 = (cyc & 1u) ? fb2b : fb2a;
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Au + 1u * 0x00DCu, static_cast<uint32_t>(next1)));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Bu + 1u * 0x00DCu, static_cast<uint32_t>(next1 >> 32)));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Au + 2u * 0x00DCu, static_cast<uint32_t>(next2)));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x060Bu + 2u * 0x00DCu, static_cast<uint32_t>(next2 >> 32)));
        rdna4_emu_tick_frame(&dev);
        CHECK(dev.dcn.pipes[1].earliest_inuse_addr == next1);
        CHECK(dev.dcn.pipes[2].earliest_inuse_addr == next2);

        /* Replug primary DP: cold CRB planner must preserve BOTH sibling DET1=7 and DET2=6 verbatim */
        rdna4_dcn4_hotplug(&dev.dcn, 0u, true, false);
        const rdna4det::CrbPlan coldCrb =
            rdna4hdmiauto::plan_primary_cold_crb_preserving_siblings(dhw, /*primaryPipe=*/0u, 4u);
        CHECK(coldCrb.status == rdna4det::kOk);
        CHECK(coldCrb.compbufSegs == 2u && coldCrb.detSegs[0] == 6u &&
              coldCrb.detSegs[1] == 7u && coldCrb.detSegs[2] == 6u);
        CHECK(rdna4det::program_multi_pipe_det(dhw, coldCrb, 50000u) == rdna4det::kOk);

        rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + 0u, 0x00091090u));
        enable_pipe_scanout(&dev, 0u, 0u, fb0, 2560u, RDNA4_PIXFMT_ARGB2101010, 1690u);
        rdna4_emu_tick_frame(&dev);

        /* Verify DIG routing, DET allocations, OTG DTO, and disjoint scanout across all 3 heads */
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4modeset::kSeg2Dig0FeCntl + 1u * rdna4modeset::kSeg2DigStride) & 7u) == 1u);
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4modeset::kSeg2Dig0FeCntl + 2u * rdna4modeset::kSeg2DigStride) & 7u) == 2u);
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4det::kSeg2Det0Ctrl + 1u) & rdna4det::kDetSizeMask) == 7u);
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4det::kSeg2Det0Ctrl + 2u) & rdna4det::kDetSizeMask) == 6u);
        CHECK((rdna4_dcn4_read_seg(&dev.dcn, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + 0u) & 0x1090u) == 0x1090u);
        CHECK(dev.dcn.pipes[0].earliest_inuse_addr == fb0);
        CHECK(dev.dcn.pipes[1].earliest_inuse_addr == next1);
        CHECK(dev.dcn.pipes[2].earliest_inuse_addr == next2);
    }
    CHECK(dev.dcn.pipes[1].flip_count >= 10u && dev.dcn.pipes[2].flip_count >= 10u);
    CHECK(dev.traps.total_recorded == 0u);

    rdna4_emu_destroy(&dev);
}

/* ---- Test 12: Dual 4K160 + 4K120 FAMS2 v2.1 Multi-Stream Traps & Safe Ordering ---- */
static void test_dual_4k_fams2_v21_traps_and_safe_transitions() {
    const rdna4_sku_id_t skus[2] = {
        RDNA4_SKU_NAVI44_FULL_BAR,
        RDNA4_SKU_NAVI48_16G_FULL_BAR,
    };

    for (uint32_t s = 0u; s < 2u; ++s) {
        rdna4_emu_device_t dev;
        CHECK(rdna4_emu_init(&dev, skus[s], nullptr));

        const auto edid4k160 = preset_4k160_frl_dsc();
        auto edid4k120 = preset_4k160_frl_dsc();
        edid4k120.refresh_hz = 120u;
        CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 0u, RDNA4_PORT_DP_SST, &edid4k160, RDNA4_FRL_NONE));
        CHECK(rdna4_dcn4_attach_sink(&dev.dcn, 1u, RDNA4_PORT_HDMI_FRL, &edid4k120, RDNA4_FRL_4X12));
        rdna4_dcn4_set_link_trained(&dev.dcn, 0u, true, 0x1Eu, 4u);
        rdna4_dcn4_set_link_trained(&dev.dcn, 1u, true, 0u, 4u);

        power_on_pipe(&dev, 1u);
        /* Legal dual-stream CRB budget: COMPBUF=3, DET0=9, DET1=9 -> 21 <= 21 */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BAu, 3u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BBu, 9u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x04BCu, 9u));

        const uint64_t fb0 = RDNA4_VRAM_MC_BASE + 0x04000000ULL;
        const uint64_t fb1 = RDNA4_VRAM_MC_BASE + 0x08000000ULL;
        enable_pipe_scanout(&dev, 0u, 0u, fb0, 3840u, RDNA4_PIXFMT_ARGB8888, 2250u);
        enable_pipe_scanout(&dev, 1u, 1u, fb1, 3840u, RDNA4_PIXFMT_ARGB8888, 2250u);

        /* Unpin UCLK and arm dual-stream FAMS2 (OTG0 + OTG1 = 0x3) */
        rdna4_emu_mmio_write32(&dev, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_82,
                               (RDNA4_PPCLK_UCLK << 16) | 96u);
        rdna4_emu_mmio_write32(&dev, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_66,
                               RDNA4_PPSMC_SET_HARD_MIN_BY_FREQ);
        CHECK(rdna4_emu_mmio_read32(&dev, RDNA4_MP1_SEG1_BASE + RDNA4_MP1_C2PMSG_90) ==
              RDNA4_SMU_RESP_OK);

        /* Verify INBOX0 lock + unlock ACK via SCRATCH17 with exact driver wire words */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4fams2::kSeg2DmubScratch17, 0u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4fams2::kSeg2DmubInbox0Wptr,
                                   rdna4fams2::encode_inbox0_hw_lock(true)));
        CHECK(rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4fams2::kSeg2DmubScratch17) != 0u);
        CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, true, 0x3u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4fams2::kSeg2DmubScratch17, 0u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4fams2::kSeg2DmubInbox0Wptr,
                                   rdna4fams2::encode_inbox0_hw_lock(false)));
        CHECK(rdna4_dcn4_read_seg(&dev.dcn, 2u, rdna4fams2::kSeg2DmubScratch17) != 0u);

        CHECK(rdna4_smu_fams2_is_active(&dev.psp_smu));
        CHECK(dev.psp_smu.smu.curr_clk_mhz[RDNA4_PPCLK_UCLK] == 96u);
        CHECK(rdna4_dcn4_check_invariants(&dev.dcn));
        rdna4_emu_tick_frame(&dev);
        CHECK(dev.traps.total_recorded == 0u);

        /* VRR on SECONDARY OTG1 while dual-stream FAMS2 is armed MUST trap! */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u,
                                   rdna4vrr::kSeg2Otg0VTotalControl + 0x80u,
                                   rdna4vrr::kOtgVTotalMinSel | rdna4vrr::kOtgVTotalMaxSel));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_VRR_CONFLICT) == 1u);
        /* Clear VRR on OTG1 */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, rdna4vrr::kSeg2Otg0VTotalControl + 0x80u, 0u));

        /* Disabling OTG1 (modeset/unplug/DPMS) while FAMS2 is armed MUST trap! */
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 0x80u, 0u));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION) == 1u);

        /* Safe transition: disarm FAMS2 first -> re-enable OTG1 -> re-arm 0x3 -> zero new traps */
        CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, false, 0u));
        const uint32_t topo_before =
            rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION);
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 0x80u, 1u));
        CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, true, 0x3u));
        CHECK(rdna4_dcn4_check_invariants(&dev.dcn));
        rdna4_emu_tick_frame(&dev);
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION) ==
              topo_before);

        /* Stale subset mask (0x1 when 0x3 lit) MUST trap on check_invariants */
        CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, true, 0x1u));
        CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION) ==
              topo_before + 1u);

        /* Unlit OTG in stream mask (0x7 when only 0x3 lit) MUST trap on check_invariants */
        CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, true, 0x7u));
        CHECK(!rdna4_dcn4_check_invariants(&dev.dcn));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION) ==
              topo_before + 2u);

        /* Enabling OTG2 while FAMS2 is armed for 0x3 MUST trap! */
        CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, true, 0x3u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 2u * 0x80u, 1u));
        CHECK(rdna4_trap_count_code(&dev.traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION) ==
              topo_before + 3u);

        /* Clean disarm before teardown */
        CHECK(rdna4_smu_fams2_configure(&dev.psp_smu, false, 0u));
        CHECK(rdna4_dcn4_write_seg(&dev.dcn, 2u, 0x1B43u + 2u * 0x80u, 0u));
        rdna4_emu_destroy(&dev);
    }
}

} // namespace

int main() {
    std::printf("Heterogeneous Multi-Display Stress Matrix CI:\n");
    RUN_TEST(test_atombios_direct_path_binding_both_skus);
    RUN_TEST(test_single_pipe_2560x1600_240_det_and_ogam);
    RUN_TEST(test_hdmi_tmds_frl_degraded_cable_and_ced);
    RUN_TEST(test_hf_eeodb_edid_and_corruption_matrix);
    RUN_TEST(test_odm_2to1_mst_daisy_chain_and_dual_same_geom);
    RUN_TEST(test_four_head_topology_and_dynamic_storms);
    RUN_TEST(test_all_dcn4_hardware_invariant_traps);
    RUN_TEST(test_garnet_pure_secplane_vrr_hdmi_odm_integration);
    RUN_TEST(test_dp_unplug_replug_preserves_hdmi_dig_and_crb);
    RUN_TEST(test_hdmi_frl_transient_scdc_nack_and_tmds_fallback);
    RUN_TEST(test_three_display_mixed_spec_crb_storm_and_non_hijack);
    RUN_TEST(test_dual_4k_fams2_v21_traps_and_safe_transitions);
    std::printf("Multi-Display Stress CI summary: %u/%u PASSED\n", g_tests_passed, g_tests_run);
    return (g_tests_passed == g_tests_run) ? 0 : 1;
}
