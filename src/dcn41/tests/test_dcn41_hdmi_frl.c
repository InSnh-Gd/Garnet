/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Host C11 ASan+UBSan unit tests for DCN 4.01 HPO HDMI 2.1 FRL register engine
 * and integer Tri-Byte / borrow-mode calculator.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dcn41.h"
#include "dcn41_allow.h"
#include "dcn41_hdmi_frl.h"

static unsigned g_checks = 0u;
static unsigned g_fails = 0u;

#define CHECK(cond, msg) do { \
    ++g_checks; \
    if (!(cond)) { \
        ++g_fails; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
    } \
} while (0)

struct mock_reg_entry {
    uint32_t seg;
    uint32_t off;
    uint32_t val;
};

struct mock_hw {
    struct mock_reg_entry regs[128];
    size_t   count;
    uint32_t vpg4_sram[DCN41_HPO_HDMI_VPG4_SLOTS][DCN41_HPO_HDMI_PACKET_DWORDS];
    uint32_t vpg4_idx;
    uint32_t delay_total_us;
    uint32_t write_count;
    bool     fail_write;
    bool     fail_read;
    bool     force_clk_timeout;
    bool     inject_vpg_conflict_once;
    bool     conflict_active;
    struct dcn41_allow_state allow;
    uint32_t seg_bases[DCN41_NUM_SEGS];
};

static uint32_t *mock_find_or_add(struct mock_hw *m, uint32_t seg, uint32_t off)
{
    for (size_t i = 0u; i < m->count; ++i) {
        if (m->regs[i].seg == seg && m->regs[i].off == off) {
            return &m->regs[i].val;
        }
    }
    if (m->count >= sizeof(m->regs) / sizeof(m->regs[0])) {
        return NULL;
    }
    m->regs[m->count].seg = seg;
    m->regs[m->count].off = off;
    m->regs[m->count].val = 0u;
    return &m->regs[m->count++].val;
}

static uint32_t mock_get(const struct mock_hw *m, uint32_t seg, uint32_t off)
{
    for (size_t i = 0u; i < m->count; ++i) {
        if (m->regs[i].seg == seg && m->regs[i].off == off) {
            return m->regs[i].val;
        }
    }
    return 0u;
}

static uint32_t mock_rd(void *cookie, uint32_t seg, uint32_t off)
{
    struct mock_hw *m = (struct mock_hw *)cookie;
    if (m->fail_read || seg >= DCN41_NUM_SEGS) {
        return 0xFFFFFFFFu;
    }
    uint32_t val = mock_get(m, seg, off);
    if (seg == 3u && off == DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL) {
        val &= ~DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK;
        if (!m->force_clk_timeout && (val & DCN41_HDMI_LE_CLK_EN_MASK) != 0u) {
            val |= DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK;
        }
    } else if (seg == 3u && off == DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL) {
        val &= ~(DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK);
        if (!m->force_clk_timeout && (val & DCN41_HDMI_SE_CLK_EN_MASK) != 0u) {
            val |= DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK;
        }
    } else if (seg == 3u && off == DCN41_SEG3_HDMI_TB_ENC_CONTROL) {
        val &= ~DCN41_HDMI_TB_CTRL_RESET_DONE_MASK;
        if ((val & DCN41_HDMI_TB_CTRL_RESET_MASK) != 0u) {
            val |= DCN41_HDMI_TB_CTRL_RESET_DONE_MASK;
        }
    } else if (seg == 3u && off == DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) {
        val &= ~DCN41_HDMI_SE_FIFO_RESET_DONE_MASK;
        if ((val & DCN41_HDMI_SE_FIFO_RESET_MASK) != 0u) {
            val |= DCN41_HDMI_SE_FIFO_RESET_DONE_MASK;
        }
    } else if (seg == 3u && off == DCN41_SEG3_VPG4_GENERIC_STATUS) {
        if (m->conflict_active) {
            val |= DCN41_VPG4_STATUS_CONFLICT_MASK;
        }
    }
    return val;
}

static bool mock_wr(void *cookie, uint32_t seg, uint32_t off, uint32_t val)
{
    struct mock_hw *m = (struct mock_hw *)cookie;
    if (m->fail_write || seg >= DCN41_NUM_SEGS) {
        return false;
    }
    /* Every single write must pass the real DCN 4.01 hardware allowlist. */
    uint32_t abs_dw = m->seg_bases[seg] + off;
    if (!dcn41_allow_write(&m->allow, abs_dw, val, "test-frl")) {
        fprintf(stderr, "FAIL: allowlist rejected seg%u+%#x (abs %#x)\n", seg, off, abs_dw);
        ++g_fails;
        return false;
    }
    uint32_t *slot = mock_find_or_add(m, seg, off);
    if (slot == NULL) {
        return false;
    }
    *slot = val;
    ++m->write_count;

    if (seg == 3u && off == DCN41_SEG3_VPG4_GEN_PKT_ACCESS_CTRL) {
        m->vpg4_idx = val & 0xFFu;
    } else if (seg == 3u && off == DCN41_SEG3_VPG4_GEN_PKT_DATA) {
        uint32_t pkt_slot = m->vpg4_idx / DCN41_HPO_HDMI_PACKET_DWORDS;
        uint32_t dw_idx = m->vpg4_idx % DCN41_HPO_HDMI_PACKET_DWORDS;
        if (pkt_slot < DCN41_HPO_HDMI_VPG4_SLOTS) {
            m->vpg4_sram[pkt_slot][dw_idx] = val;
        }
        ++m->vpg4_idx;
        if (m->inject_vpg_conflict_once && dw_idx == 8u) {
            m->conflict_active = true;
            m->inject_vpg_conflict_once = false;
        }
    } else if (seg == 3u && off == DCN41_SEG3_VPG4_GENERIC_STATUS) {
        if ((val & DCN41_VPG4_STATUS_CONFLICT_CLR_MASK) != 0u) {
            m->conflict_active = false;
        }
    }
    return true;
}

static void mock_delay(void *cookie, uint32_t us)
{
    struct mock_hw *m = (struct mock_hw *)cookie;
    m->delay_total_us += us;
}

static void mock_init(struct mock_hw *m, struct dcn41_hdmi_frl_io *io)
{
    memset(m, 0, sizeof(*m));
    m->seg_bases[0] = DCN41_SEG0_EXPECTED;
    m->seg_bases[1] = DCN41_SEG1_EXPECTED;
    m->seg_bases[2] = DCN41_SEG2_EXPECTED;
    m->seg_bases[3] = DCN41_SEG3_EXPECTED;
    m->seg_bases[4] = DCN41_SEG4_EXPECTED;
    (void)dcn41_allow_init(&m->allow, m->seg_bases, 0x00020000u);

    io->cookie = m;
    io->rd_seg = mock_rd;
    io->wr_seg = mock_wr;
    io->delay_us = mock_delay;
}

static void test_allowlist_coverage(void)
{
    const uint32_t segs[DCN41_NUM_SEGS] = {
        DCN41_SEG0_EXPECTED, DCN41_SEG1_EXPECTED, DCN41_SEG2_EXPECTED,
        DCN41_SEG3_EXPECTED, DCN41_SEG4_EXPECTED
    };
    const struct dcn41_hpo_hdmi_reg_ref *table = NULL;
    size_t count = dcn41_hdmi_frl_register_table(&table);
    CHECK(count >= 40u && table != NULL, "register table populated");

    for (size_t i = 0u; i < count; ++i) {
        const char *blk = NULL;
        const char *reason = NULL;
        uint32_t abs_dw = segs[table[i].seg] + table[i].off;
        int rc = dcn41_allow_classify(abs_dw, 0x00020000u, &blk, &reason);
        CHECK(rc == DCN41_ALLOW_OK, table[i].name);
        CHECK(!dcn41_is_read_hazard(abs_dw), "no read hazard in HPO HDMI table");
    }
}

static void test_rate_info(void)
{
    struct dcn41_frl_rate_info info;
    CHECK(!dcn41_hdmi_frl_rate_info(0u, &info), "rate 0 rejected");
    CHECK(!dcn41_hdmi_frl_rate_info(7u, &info), "rate 7 rejected");
    CHECK(!dcn41_hdmi_frl_rate_info(1u, NULL), "null output rejected");

    static const uint8_t exp_lanes[6] = { 3u, 3u, 4u, 4u, 4u, 4u };
    static const uint8_t exp_gbps[6]  = { 3u, 6u, 6u, 8u, 10u, 12u };
    for (uint8_t c = 1u; c <= 6u; ++c) {
        CHECK(dcn41_hdmi_frl_rate_info(c, &info), "rate 1..6 valid");
        CHECK(info.lanes == exp_lanes[c - 1u], "lane count matches");
        CHECK(info.lane_gbps == exp_gbps[c - 1u], "lane gbps matches");
        CHECK(info.raw_kbps == (uint64_t)exp_lanes[c - 1u] * exp_gbps[c - 1u] * 1000000ULL,
              "raw kbps exact");
    }
    CHECK(dcn41_hdmi_frl_rate_info(6u, &info) && info.char_clk_khz == 666667u, "FRL6 char clk 666.667 MHz");
}

static void test_tb_uncompressed_matrix(void)
{
    struct dcn41_frl_tb_input in;
    struct dcn41_frl_tb_params out;

    /* 3840x2160@120Hz CTA-861 (h_active=3840, h_blank=560, pclk=1188000 kHz), 10 bpc RGB:
     * Needs ~35.64 Gbps -> fails FRL4 (32G), succeeds FRL5 (40G) and FRL6 (48G). */
    memset(&in, 0, sizeof(in));
    in.pixel_clock_khz = 1188000u;
    in.h_active = 3840u;
    in.h_blank = 560u;
    in.bpc = 10u;
    in.pixel_encoding = DCN41_FRL_ENC_RGB444;
    in.audio_sample_hz = 48000u;
    in.audio_channels = 2u;

    in.frl_rate_code = 4u; /* 32 Gbps */
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) != DCN41_FRL_OK, "4K120 10bpc fails FRL4");

    in.frl_rate_code = 5u; /* 40 Gbps */
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) == DCN41_FRL_OK, "4K120 10bpc fits FRL5");
    CHECK(out.tb_active == 4800u, "4K 10bpc tb_active = 4800");
    CHECK(out.tb_blank == 700u, "4K 10bpc tb_blank = 700");
    CHECK(out.tb_borrowed <= DCN41_FRL_TB_BORROWED_MAX, "4K120 borrow within limit");

    /* 3840x2160@160Hz CVT-RB2 (h_active=3840, h_blank=160, pclk=1456000 kHz), 10 bpc RGB:
     * Raw video = 43.68 Gbps -> requires DSC or FRL6 check (narrow blank triggers borrow check). */
    in.pixel_clock_khz = 1456000u;
    in.h_active = 3840u;
    in.h_blank = 160u;
    in.bpc = 10u;
    in.frl_rate_code = 5u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) != DCN41_FRL_OK, "4K160 10bpc uncomp fails FRL5");

    /* 2560x1440@240Hz CVT-RB2 (h_active=2560, h_blank=160, pclk=980000 kHz), 8 bpc RGB -> FRL4 (32G) */
    in.pixel_clock_khz = 980000u;
    in.h_active = 2560u;
    in.h_blank = 160u;
    in.bpc = 8u;
    in.frl_rate_code = 4u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) == DCN41_FRL_OK, "1440p240 8bpc fits FRL4");

    /* 1920x1080@120Hz CTA-861 (h_active=1920, h_blank=280, pclk=297000 kHz), 8 bpc RGB -> FRL1 (9G) */
    in.pixel_clock_khz = 297000u;
    in.h_active = 1920u;
    in.h_blank = 280u;
    in.bpc = 8u;
    in.frl_rate_code = 1u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) == DCN41_FRL_OK, "1080p120 8bpc fits FRL1");
}

static void test_tb_dsc_compressed_matrix(void)
{
    struct dcn41_frl_tb_input in;
    struct dcn41_frl_tb_params out;

    /* 3840x2160@160Hz + DSC 1.2a (4 slices x 960 px, 12 bpp = 192 x16) -> fits FRL3 (24G) & FRL4 (32G) */
    memset(&in, 0, sizeof(in));
    in.pixel_clock_khz = 1456000u;
    in.h_active = 3840u;
    in.h_blank = 160u;
    in.bpc = 10u;
    in.pixel_encoding = DCN41_FRL_ENC_RGB444;
    in.compressed = 1u;
    in.dsc_slices_h = 4u;
    in.dsc_slice_width = 960u;
    in.dsc_bpp_x16 = 192u; /* 12.0 bpp */
    in.audio_sample_hz = 48000u;
    in.audio_channels = 2u;

    in.frl_rate_code = 3u; /* 24 Gbps */
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) == DCN41_FRL_OK, "4K160 DSC 12bpp fits FRL3");
    CHECK(out.hc_active_target == 1920u, "4K DSC 12bpp hc_active = 1920");
    CHECK((out.hc_blank_target % 4u) == 0u && out.hc_blank_target >= out.blank_audio_min,
          "hc_blank_target is multiple of 4 and >= audio min");

    /* 3840x2160@240Hz + DSC 1.2a (4 slices x 960 px, 10 bpp = 160 x16) -> fits FRL5 (40G) / FRL6 (48G) */
    in.pixel_clock_khz = 2200000u;
    in.h_active = 3840u;
    in.h_blank = 160u;
    in.dsc_bpp_x16 = 160u; /* 10.0 bpp */
    in.frl_rate_code = 5u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) == DCN41_FRL_OK, "4K240 DSC 10bpp fits FRL5");

    /* 7680x4320@60Hz (8K60, pclk=2376000 kHz, h_blank=1120) + DSC 1.2a (8 slices x 960 px, 12 bpp) -> fits FRL5/FRL6 */
    in.pixel_clock_khz = 2376000u;
    in.h_active = 7680u;
    in.h_blank = 1120u;
    in.dsc_slices_h = 8u;
    in.dsc_slice_width = 960u;
    in.dsc_bpp_x16 = 192u; /* 12.0 bpp */
    in.frl_rate_code = 5u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) == DCN41_FRL_OK, "8K60 DSC 12bpp fits FRL5");
    CHECK(out.hc_active_target == 3840u, "8K DSC 12bpp hc_active = 3840");

    /* 8K60 DSC 12bpp must fail FRL2 (18 Gbps) */
    in.frl_rate_code = 2u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) != DCN41_FRL_OK, "8K60 DSC 12bpp fails FRL2");

    /* Invalid DSC args rejected */
    in.dsc_slices_h = 0u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&in, &out) == DCN41_FRL_E_ARG, "0 slices rejected");
}

static void test_hpo_register_lifecycle(void)
{
    struct mock_hw m;
    struct dcn41_hdmi_frl_io io;
    mock_init(&m, &io);

    /* 1. Enable HPO HDMI stream clocks on OTG 1 BEFORE PHY enable (must NOT mux PHYD18CLK yet). */
    CHECK(dcn41_hpo_hdmi_enable_stream_clocks(&io, 1u) == DCN41_FRL_OK, "enable_stream_clocks ok");
    CHECK((mock_get(&m, 1u, DCN41_SEG1_DTBCLK_P_CNTL) &
           (DCN41_DTBCLK_P_SRC_MASK(1u) | DCN41_DTBCLK_P_EN_MASK(1u))) ==
          ((DCN41_DTBCLK_P_SRC_DPREFCLK << DCN41_DTBCLK_P_SRC_SHIFT(1u)) | DCN41_DTBCLK_P_EN_MASK(1u)),
          "DTBCLK_P1 routed from live DPREFCLK (src=0) and enabled");
    CHECK(mock_get(&m, 2u, DCN41_SEG2_HDMISTREAMCLK0_DTO_PARAM) == 0u,
          "HDMISTREAMCLK0 DTO bypassed (0) for direct 1:1 DTBCLK_P pass-through");
    CHECK((mock_get(&m, 2u, DCN41_SEG2_OTG0_CONTROL + 1u * DCN41_SEG2_OTG_STRIDE) &
           DCN41_OTG_OUT_MUX_MASK) == (DCN41_OTG_OUT_MUX_HPO << DCN41_OTG_OUT_MUX_SHIFT),
          "OTG1 OUT_MUX set to 2 (HPO)");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HPO_TOP_CLOCK_CONTROL) & DCN41_HPO_TOP_CLK_HDMI_UNMASK) ==
          DCN41_HPO_TOP_CLK_HDMI_UNMASK && (DCN41_HPO_TOP_CLK_HDMI_UNMASK & 0x30u) == 0x30u,
          "HPO_TOP HDMI clocks unmasked including HPO_SOCCLK");
    CHECK((mock_get(&m, 2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL) & DCN41_HDMICHARCLK0_EN_MASK) == 0u &&
          (mock_get(&m, 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 2u) & DCN41_PHYSYMCLK_SRC_SEL_MASK) == 0u &&
          (mock_get(&m, 2u, DCN41_SEG2_PHY_MUX0_CONTROL + 2u * DCN41_SEG2_PHY_MUX_STRIDE) &
           DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_DIG,
          "enable_stream_clocks does not mux HDMICHARCLK0, PHYCSYMCLK, or PHY_MUX2 before PHY enable");

    /* 1b. Enable char clocks and PHY_MUX on PHY 2 after PHY enable. */
    CHECK(dcn41_hpo_hdmi_enable_char_clocks(&io, 2u) == DCN41_FRL_OK, "enable_char_clocks ok");
    CHECK((mock_get(&m, 2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL) &
           (DCN41_HDMICHARCLK0_SRC_SEL_MASK | DCN41_HDMICHARCLK0_EN_MASK)) ==
          ((2u << DCN41_HDMICHARCLK0_SRC_SEL_SHIFT) | DCN41_HDMICHARCLK0_EN_MASK),
          "HDMICHARCLK0 enabled from PHY 2");
    CHECK((mock_get(&m, 2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 2u) & DCN41_PHYSYMCLK_SRC_SEL_MASK) ==
          (DCN41_PHYSYMCLK_SRC_PHYD18CLK << DCN41_PHYSYMCLK_SRC_SEL_SHIFT),
          "PHYCSYMCLK sourced from PHYD18CLK");
    CHECK((mock_get(&m, 2u, DCN41_SEG2_PHY_MUX0_CONTROL + 2u * DCN41_SEG2_PHY_MUX_STRIDE) &
           (DCN41_PHY_MUX_ENC_TYPE_MASK | DCN41_PHY_MUX_HPO_HDMI_SEL_MASK)) ==
          DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL,
          "PHY_MUX2 routed to HPO HDMI_FRL (1) with HPO_HDMI_ENC_SEL=0");

    /* 2. Enable FRL link encoder (FRL6 = 4 lanes) in training mode, set per-lane LTP, then exit training. */
    CHECK(dcn41_hpo_hdmi_link_enable(&io, 6u, true) == DCN41_FRL_OK, "link_enable FRL6 ok");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG) &
           (DCN41_HDMI_FRL_CFG_LANE_COUNT_4_MASK | DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK)) ==
          (DCN41_HDMI_FRL_CFG_LANE_COUNT_4_MASK | DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK),
          "FRL6 4-lane + training enabled");

    uint8_t ltps[4] = { 5u, 6u, 7u, 8u };
    CHECK(dcn41_hpo_hdmi_link_set_training(&io, 6u, true, ltps) == DCN41_FRL_OK, "set_training ok");
    uint32_t cfg = mock_get(&m, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG);
    CHECK(((cfg >> 16) & 0x0Fu) == 4u && ((cfg >> 20) & 0x0Fu) == 5u &&
          ((cfg >> 24) & 0x0Fu) == 6u && ((cfg >> 28) & 0x0Fu) == 7u,
          "all 4 lane LTP nibbles programmed 0-based (SCDC 5..8 -> HW 4..7)");

    uint8_t ltps_partial[4] = { 0u, 2u, 0u, 8u };
    CHECK(dcn41_hpo_hdmi_link_set_training(&io, 6u, true, ltps_partial) == DCN41_FRL_OK,
          "set_training partial update ok");
    cfg = mock_get(&m, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG);
    CHECK(((cfg >> 16) & 0x0Fu) == 4u && ((cfg >> 20) & 0x0Fu) == 1u &&
          ((cfg >> 24) & 0x0Fu) == 6u && ((cfg >> 28) & 0x0Fu) == 7u,
          "SCDC LTP=0 preserves existing lane pattern while 2->1 and 8->7");

    uint8_t ltps_bad[4] = { 9u, 1u, 1u, 1u };
    CHECK(dcn41_hpo_hdmi_link_set_training(&io, 6u, true, ltps_bad) == DCN41_FRL_E_ARG,
          "SCDC LTP > 8 rejected with DCN41_FRL_E_ARG");

    CHECK(dcn41_hpo_hdmi_link_set_training(&io, 6u, false, NULL) == DCN41_FRL_OK, "exit training ok");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_FRL_ENC_CONFIG) & DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK) == 0u,
          "training bit cleared after LTS:P");

    /* 3. Configure and enable stream encoder + Tri-Byte encoder for 4K160 DSC 1.2a. */
    struct dcn41_frl_tb_input tbin;
    memset(&tbin, 0, sizeof(tbin));
    tbin.frl_rate_code = 6u;
    tbin.pixel_clock_khz = 1456000u;
    tbin.h_active = 3840u;
    tbin.h_blank = 160u;
    tbin.bpc = 10u;
    tbin.pixel_encoding = DCN41_FRL_ENC_RGB444;
    tbin.compressed = 1u;
    tbin.dsc_slices_h = 4u;
    tbin.dsc_slice_width = 960u;
    tbin.dsc_bpp_x16 = 192u;

    struct dcn41_hpo_hdmi_stream_cfg scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.otg = 1u;
    scfg.phy = 2u;
    scfg.bpc = 10u;
    scfg.pixel_encoding = DCN41_FRL_ENC_RGB444;
    scfg.compressed = 1u;
    CHECK(dcn41_hdmi_frl_calc_tb_params(&tbin, &scfg.tb) == DCN41_FRL_OK, "4K160 DSC TB params ok");
    CHECK(dcn41_hpo_hdmi_stream_configure(&io, &scfg) == DCN41_FRL_OK, "stream_configure ok");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT) & DCN41_HDMI_TB_PF_DSC_MODE_MASK) ==
          (1u << DCN41_HDMI_TB_PF_DSC_MODE_SHIFT), "TB DSC_MODE enabled");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_DB_CONTROL) & DCN41_HDMI_TB_DB_DISABLE_MASK) != 0u,
          "TB DB_DISABLE set during initial configuration");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_PACKET_CONTROL) & DCN41_HDMI_TB_PKT_MAX_PER_LINE_MASK) != 0u,
          "TB MAX_PACKETS_PER_LINE programmed");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL1) &
           (DCN41_HDMI_TB_VBI1_GC_SEND_MASK | DCN41_HDMI_TB_VBI1_GC_CONT_MASK |
            DCN41_HDMI_TB_VBI1_ACP_SEND_MASK)) ==
          (DCN41_HDMI_TB_VBI1_GC_SEND_MASK | DCN41_HDMI_TB_VBI1_GC_CONT_MASK),
          "TB VBI1 enables GC_SEND|GC_CONT and clears ACP_SEND");
    CHECK(mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_HC_ACTIVE_BLANK) ==
          ((scfg.tb.hc_active_target & 0x7FFFu) | ((scfg.tb.hc_blank_target & 0x7FFFu) << 16)),
          "HC_ACTIVE_BLANK programmed");

    /* 4. Upload VPG4 packets (AVI slot 0 + CVTEM EMP slot 4 & slot 9 across both CONTROL0 and CONTROL1),
     *    exercising conflict-retry on slot 4. */
    uint8_t pkt[36];
    for (uint32_t i = 0u; i < 36u; ++i) pkt[i] = (uint8_t)(0xA0u + i);
    CHECK(dcn41_hpo_hdmi_upload_vpg4_packet(&io, 0u, pkt, 2u, false, true) == DCN41_FRL_OK,
          "VPG4 slot 0 AVI upload ok");
    CHECK(m.vpg4_sram[0][0] == 0xA3A2A1A0u, "VPG4 slot 0 dword 0 byte order");

    m.inject_vpg_conflict_once = true;
    pkt[0] = 0x7Fu;
    CHECK(dcn41_hpo_hdmi_upload_vpg4_packet(&io, 4u, pkt, 1u, true, true) == DCN41_FRL_OK,
          "VPG4 slot 4 EMP upload survives single write conflict");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 2u) & 0xFFFFu) == 0x8001u,
          "slot 4 line=1 + EMP bit set");

    CHECK(dcn41_hpo_hdmi_upload_vpg4_packet(&io, 9u, pkt, 1u, true, true) == DCN41_FRL_OK,
          "VPG4 slot 9 EMP upload ok (CONTROL1)");
    CHECK(((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1) >> 4) & 0x0Fu) == 3u,
          "slot 9 SEND+CONT set in CONTROL1");
    CHECK(((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 4u) >> 16) & 0xFFFFu) == 0x8001u,
          "slot 9 high-half line=1 + EMP bit set");

    /* 5. Enable stream & unmute, then test 2:1 ODM Dual-DSC + frame-update VPG4, then disable & restore DIO clocks cleanly. */
    CHECK(dcn41_hpo_hdmi_stream_enable(&io, &scfg) == DCN41_FRL_OK, "stream_enable ok");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL) & DCN41_HDMI_TB_CTRL_EN_MASK) != 0u,
          "TB encoder enabled");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) &
           (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK)) ==
          DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK,
          "1:1 DSC sets FIFO ENC_TYPE=1 and COMP_FMT=0");
    CHECK(dcn41_hpo_hdmi_stream_set_avmute(&io, false) == DCN41_FRL_OK, "AVMUTE cleared");

    /* 5a. Frame-synchronized VPG4 update (CVTEM New=0 transition), DCN 4.01 borrow enum encoding,
     *     and 2:1 ODM RGB444 vs subsampled DSC/FIFO pixel-format encoding. */
    CHECK(DCN41_FRL_BORROW_NONE == 0 &&
          DCN41_FRL_BORROW_FROM_ACTIVE == 1 &&
          DCN41_FRL_BORROW_FROM_BLANK == 2,
          "DCN 4.01 FRL borrow mode enum matches hardware (0=none, 1=from_active, 2=from_blank)");
    pkt[4] = 0x06u;
    CHECK(dcn41_hpo_hdmi_upload_vpg4_packet_ex(&io, 4u, pkt, 2u, false, true, true) == DCN41_FRL_OK,
          "VPG4 slot 4 frame-synchronized update ok");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_VPG4_GSP_FRAME_UPDATE_CTRL) & (1u << 4)) != 0u,
          "frame_update=true triggers VPG4_GSP_FRAME_UPDATE_CTRL");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 2u) & 0xFFFFu) == 0x0002u,
          "slot 4 line=2 + EMP=0 programmed");

    /* 2:1 ODM RGB444 DSC: DSC_MODE must remain 1 (444) and FIFO COMP_FMT must remain 0. */
    scfg.odm_combine = 1u;
    scfg.pixel_encoding = DCN41_FRL_ENC_RGB444;
    scfg.compressed = 1u;
    CHECK(dcn41_hpo_hdmi_stream_configure(&io, &scfg) == DCN41_FRL_OK, "2:1 ODM RGB444 Dual-DSC stream_configure ok");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT) & DCN41_HDMI_TB_PF_DSC_MODE_MASK) ==
          (1u << DCN41_HDMI_TB_PF_DSC_MODE_SHIFT), "2:1 ODM RGB444 Dual-DSC keeps TB DSC_MODE=1");
    CHECK(dcn41_hpo_hdmi_stream_enable(&io, &scfg) == DCN41_FRL_OK, "2:1 ODM RGB444 Dual-DSC stream_enable ok");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) &
           (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK)) ==
          DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK,
          "2:1 ODM RGB444 Dual-DSC sets FIFO ENC_TYPE=1 and COMP_FMT=0");

    /* Subsampled YCbCr420 & YCbCr422 DSC: DSC_MODE=2 and FIFO COMP_FMT=1. */
    scfg.pixel_encoding = DCN41_FRL_ENC_YCBCR420;
    CHECK(dcn41_hpo_hdmi_stream_configure(&io, &scfg) == DCN41_FRL_OK &&
          (mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT) & DCN41_HDMI_TB_PF_DSC_MODE_MASK) ==
              (2u << DCN41_HDMI_TB_PF_DSC_MODE_SHIFT) &&
          dcn41_hpo_hdmi_stream_enable(&io, &scfg) == DCN41_FRL_OK &&
          (mock_get(&m, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) &
           (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK)) ==
              (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK),
          "YCbCr420 DSC sets TB DSC_MODE=2 and FIFO COMP_FMT=1");
    scfg.pixel_encoding = DCN41_FRL_ENC_YCBCR422;
    CHECK(dcn41_hpo_hdmi_stream_configure(&io, &scfg) == DCN41_FRL_OK &&
          (mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT) & DCN41_HDMI_TB_PF_DSC_MODE_MASK) ==
              (2u << DCN41_HDMI_TB_PF_DSC_MODE_SHIFT) &&
          dcn41_hpo_hdmi_stream_enable(&io, &scfg) == DCN41_FRL_OK &&
          (mock_get(&m, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) &
           (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK)) ==
              (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK),
          "YCbCr422 DSC sets TB DSC_MODE=2 and FIFO COMP_FMT=1");

    /* Uncompressed 2:1 ODM: UNCOMP_FMT=0 for RGB444 and YCbCr422, UNCOMP_FMT=1 ONLY for YCbCr420. */
    scfg.compressed = 0u;
    scfg.pixel_encoding = DCN41_FRL_ENC_RGB444;
    CHECK(dcn41_hpo_hdmi_stream_configure(&io, &scfg) == DCN41_FRL_OK &&
          (mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT) & DCN41_HDMI_TB_PF_DSC_MODE_MASK) == 0u &&
          dcn41_hpo_hdmi_stream_enable(&io, &scfg) == DCN41_FRL_OK &&
          (mock_get(&m, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) &
           (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_UNCOMP_FMT_MASK)) == 0u,
          "2:1 ODM RGB444 uncompressed sets DSC_MODE=0, ENC_TYPE=0, UNCOMP_FMT=0");
    scfg.pixel_encoding = DCN41_FRL_ENC_YCBCR422;
    CHECK(dcn41_hpo_hdmi_stream_enable(&io, &scfg) == DCN41_FRL_OK &&
          (mock_get(&m, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) &
           (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_UNCOMP_FMT_MASK)) == 0u,
          "2:1 ODM YCbCr422 uncompressed sets ENC_TYPE=0 and UNCOMP_FMT=0");
    scfg.pixel_encoding = DCN41_FRL_ENC_YCBCR420;
    CHECK(dcn41_hpo_hdmi_stream_enable(&io, &scfg) == DCN41_FRL_OK &&
          (mock_get(&m, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) &
           (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_UNCOMP_FMT_MASK)) ==
              DCN41_HDMI_SE_FIFO_UNCOMP_FMT_MASK,
          "YCbCr420 uncompressed sets ENC_TYPE=0 and UNCOMP_FMT=1");

    CHECK(dcn41_hpo_hdmi_disable_vpg4_slot(&io, 9u) == DCN41_FRL_OK, "disable slot 9 ok");
    CHECK(((mock_get(&m, 3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1) >> 4) & 0x0Fu) == 0u,
          "slot 9 cleared in CONTROL1");
    CHECK(dcn41_hpo_hdmi_stream_disable(&io, 1u) == DCN41_FRL_OK, "stream_disable ok");
    CHECK(dcn41_hpo_hdmi_link_disable(&io) == DCN41_FRL_OK, "link_disable ok");
    CHECK(dcn41_hpo_hdmi_disable_clocks(&io, 1u, 2u) == DCN41_FRL_OK, "disable_clocks ok");
    CHECK((mock_get(&m, 2u, DCN41_SEG2_PHY_MUX0_CONTROL + 2u * DCN41_SEG2_PHY_MUX_STRIDE) &
           DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_DIG,
          "PHY_MUX2 restored to DIG (0)");
    CHECK((mock_get(&m, 2u, DCN41_SEG2_OTG0_CONTROL + 1u * DCN41_SEG2_OTG_STRIDE) &
           DCN41_OTG_OUT_MUX_MASK) == 0u, "OTG1 OUT_MUX restored to DIO (0)");
    CHECK(m.allow.refused == 0u, "zero allowlist refusals across full lifecycle");

    /* 5b. Unclocked Seg3 MMIO guard: repeated link/stream disable and set_training
     *     after clocks are off must not touch clock-gated Seg3 FRL/TB registers. */
    uint32_t writes_before_unclocked = m.write_count;
    CHECK(dcn41_hpo_hdmi_link_disable(&io) == DCN41_FRL_OK,
          "repeated link_disable after clock gate-off succeeds as no-op");
    CHECK(dcn41_hpo_hdmi_stream_disable(&io, 1u) == DCN41_FRL_OK,
          "repeated stream_disable after clock gate-off succeeds as no-op");
    CHECK(m.write_count == writes_before_unclocked,
          "zero Seg3 MMIO writes when HPO HDMI link/stream clocks are already off");
    CHECK(dcn41_hpo_hdmi_link_set_training(&io, 6u, false, NULL) == DCN41_FRL_E_IO,
          "link_set_training fails closed when charclk is off");
    CHECK(m.write_count == writes_before_unclocked,
          "failed unclocked link_set_training performs zero writes");

    /* 6. Timeout and IO failure must fail closed. */
    m.force_clk_timeout = true;
    CHECK(dcn41_hpo_hdmi_link_enable(&io, 6u, false) == DCN41_FRL_E_TIMEOUT,
          "link_enable fails closed on charclk timeout");
    CHECK((mock_get(&m, 3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL) & DCN41_HDMI_LE_CLK_EN_MASK) == 0u,
          "link_enable clears CLK_EN on charclk timeout");
    m.force_clk_timeout = false;
    m.fail_write = true;
    CHECK(dcn41_hpo_hdmi_enable_clocks(&io, 0u, 0u) == DCN41_FRL_E_IO,
          "enable_clocks fails closed on write failure");
}

int main(void)
{
    test_allowlist_coverage();
    test_rate_info();
    test_tb_uncompressed_matrix();
    test_tb_dsc_compressed_matrix();
    test_hpo_register_lifecycle();

    if (g_fails != 0u) {
        fprintf(stderr, "test_dcn41_hdmi_frl: %u/%u checks FAILED\n", g_fails, g_checks);
        return 1;
    }
    printf("test_dcn41_hdmi_frl: %u checks OK\n", g_checks);
    return 0;
}
