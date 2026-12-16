/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * DCN 4.01 HPO HDMI 2.1 FRL (up to FRL6 48 Gbps) register definitions,
 * integer HDMI 2.1a Tri-Byte / borrow-mode calculator, and hardware
 * programming helpers (DCCG clocks, HPO link/FRL encoder, HPO stream/Tri-Byte
 * encoder, and VPG4 packet generator).
 *
 * Integer-only register and Tri-Byte helpers; every register offset is
 * verified against DCN 4.01 register headers and covered by
 * dcn41_allow_ranges.h.
 */
#ifndef DCN41_HDMI_FRL_H
#define DCN41_HDMI_FRL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits ---- */
#define DCN41_HPO_HDMI_MAX_OTGS           4u
#define DCN41_HPO_HDMI_MAX_PHYS           4u
#define DCN41_HPO_HDMI_VPG4_SLOTS         15u
#define DCN41_HPO_HDMI_PACKET_BYTES       36u
#define DCN41_HPO_HDMI_PACKET_DWORDS      9u
#define DCN41_FRL_TB_BORROWED_MAX         400u
#define DCN41_FRL_C_CB                    510u
#define DCN41_FRL_RATE_MIN                1u
#define DCN41_FRL_RATE_MAX                6u

/* ---- DCN 4.01 DMU Segment 1 offsets (BASE_IDX 1) ---- */
#define DCN41_SEG1_DCCG_GATE_DISABLE_CNTL4          0x0049u
#define DCN41_SEG1_DTBCLK_P_CNTL                    0x0068u
#define DCN41_SEG1_DCCG_GATE_DISABLE_CNTL5          0x0069u
#define DCN41_SEG1_DCCG_GATE_DISABLE_CNTL2          0x007cu
#define DCN41_SEG1_DCCG_GATE_DISABLE_CNTL6          0x00a9u

#define DCN41_GATE4_HDMICHARCLK0_ROOT_DIS           0x00020000u
#define DCN41_GATE2_HDMICHARCLK0_DIS                0x00000100u
#define DCN41_GATE2_PHYSYMCLK_ROOT_DIS(phy)         (0x01000000u << (phy))
#define DCN41_GATE5_DTBCLK_P_DIS(otg)               (1u << (otg))
#define DCN41_GATE6_HDMISTREAMCLK0_ROOT_DIS         0x00008000u

#define DCN41_DTBCLK_P_SRC_SHIFT(otg)               ((otg) * 3u)
#define DCN41_DTBCLK_P_SRC_MASK(otg)                (0x3u << ((otg) * 3u))
#define DCN41_DTBCLK_P_EN_MASK(otg)                 (0x4u << ((otg) * 3u))
#define DCN41_DTBCLK_P_SRC_DPREFCLK                 0u
#define DCN41_DTBCLK_P_SRC_DTBCLK0                  2u

/* ---- DCN 4.01 DMU Segment 2 offsets (BASE_IDX 2) ---- */
#define DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL          0x004au
#define DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL            0x0052u
#define DCN41_SEG2_HDMISTREAMCLK_CNTL               0x0059u
#define DCN41_SEG2_DCCG_GATE_DISABLE_CNTL3          0x005au
#define DCN41_SEG2_HDMISTREAMCLK0_DTO_PARAM         0x005bu
#define DCN41_SEG2_PHY_MUX0_CONTROL                 0x179au
#define DCN41_SEG2_PHY_MUX_STRIDE                   0x0003u
#define DCN41_SEG2_OTG0_CONTROL                     0x1b43u
#define DCN41_SEG2_OTG_STRIDE                       0x0080u

#define DCN41_PHY_MUX_ENC_TYPE_MASK                 0x00000003u
#define DCN41_PHY_MUX_ENC_TYPE_DIG                  0u
#define DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL             1u
#define DCN41_PHY_MUX_ENC_TYPE_DP_128B132B          2u
#define DCN41_PHY_MUX_HPO_HDMI_SEL_SHIFT            4u
#define DCN41_PHY_MUX_HPO_HDMI_SEL_MASK             0x00000070u

#define DCN41_HDMICHARCLK0_EN_MASK                  0x00000001u
#define DCN41_HDMICHARCLK0_SRC_SEL_SHIFT            4u
#define DCN41_HDMICHARCLK0_SRC_SEL_MASK             0x00000070u

#define DCN41_PHYSYMCLK_EN_MASK                     0x00000001u
#define DCN41_PHYSYMCLK_SRC_SEL_SHIFT               4u
#define DCN41_PHYSYMCLK_SRC_SEL_MASK                0x00000030u
#define DCN41_PHYSYMCLK_SRC_SYMCLK                  0u
#define DCN41_PHYSYMCLK_SRC_PHYD18CLK               1u /* HDMI 2.1 FRL 18-bit char clock */
#define DCN41_PHYSYMCLK_SRC_PHYD32CLK               2u /* DP 2.1 UHBR 32-bit sym clock */

#define DCN41_HDMISTREAMCLK0_SRC_SEL_MASK           0x00000007u
#define DCN41_HDMISTREAMCLK0_EN_MASK                0x00000008u
#define DCN41_GATE3_HDMISTREAMCLK0_DIS              0x00000001u
#define DCN41_HDMISTREAMCLK0_DTO_PHASE_MASK         0x000000FFu
#define DCN41_HDMISTREAMCLK0_DTO_MODULO_SHIFT       8u
#define DCN41_HDMISTREAMCLK0_DTO_MODULO_MASK        0x0000FF00u
#define DCN41_HDMISTREAMCLK0_DTO_EN_MASK            0x00010000u

#define DCN41_OTG_OUT_MUX_SHIFT                     20u
#define DCN41_OTG_OUT_MUX_MASK                      0x00300000u
#define DCN41_OTG_OUT_MUX_DIO                       0u
#define DCN41_OTG_OUT_MUX_HPO                       2u /* Shared HPO mux (DP UHBR & HDMI FRL) */

/* ---- DCN 4.01 DMU Segment 3 offsets (BASE_IDX 3) ---- */
#define DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL    0x08d3u
#define DCN41_SEG3_HDMI_STREAM_ENC_INPUT_MUX_CTRL   0x08d5u
#define DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0       0x08d6u
#define DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL1       0x08d7u
#define DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL2       0x08d8u

#define DCN41_SEG3_HDMI_TB_ENC_CONTROL              0x08dfu
#define DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT         0x08e0u
#define DCN41_SEG3_HDMI_TB_ENC_PACKET_CONTROL       0x08e1u
#define DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL1  0x08e3u
#define DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL2  0x08e4u
#define DCN41_SEG3_HDMI_TB_ENC_GC_CONTROL           0x08e5u
#define DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0     0x08e6u
#define DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1     0x08e7u
#define DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL2     0x08e8u
#define DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE      0x08e9u
#define DCN41_SEG3_HDMI_TB_ENC_DB_CONTROL           0x08f1u
#define DCN41_SEG3_HDMI_TB_ENC_BUFFER_CONTROL       0x08fbu
#define DCN41_SEG3_HDMI_TB_ENC_MEM_CTRL             0x08feu
#define DCN41_SEG3_HDMI_TB_ENC_METADATA_PKT_CTRL    0x08ffu
#define DCN41_SEG3_HDMI_TB_ENC_H_ACTIVE_BLANK       0x0900u
#define DCN41_SEG3_HDMI_TB_ENC_HC_ACTIVE_BLANK      0x0901u
#define DCN41_SEG3_HDMI_TB_ENC_MODE                 0x0908u

#define DCN41_SEG3_VPG4_GEN_PKT_ACCESS_CTRL         0x0931u
#define DCN41_SEG3_VPG4_GEN_PKT_DATA                0x0932u
#define DCN41_SEG3_VPG4_GSP_FRAME_UPDATE_CTRL       0x0933u
#define DCN41_SEG3_VPG4_GSP_IMMED_UPDATE_CTRL       0x0934u
#define DCN41_SEG3_VPG4_GENERIC_STATUS              0x0935u
#define DCN41_SEG3_VPG4_MEM_PWR                     0x0936u

#define DCN41_SEG3_HDMI_LINK_ENC_CONTROL            0x095bu
#define DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL           0x095cu
#define DCN41_SEG3_HDMI_FRL_ENC_CONFIG              0x0965u
#define DCN41_SEG3_HDMI_FRL_ENC_CONFIG2             0x0966u
#define DCN41_SEG3_HDMI_FRL_ENC_METER_BUF_STATUS    0x0967u
#define DCN41_SEG3_HDMI_FRL_ENC_MEM_CTRL            0x0968u

#define DCN41_SEG3_HPO_TOP_CLOCK_CONTROL            0x0e43u
#define DCN41_SEG3_HPO_TOP_HW_CONTROL               0x0e44u

/* ---- HPO HDMI bitfield masks ---- */
/* DISPCLK[1:0] | SOCCLK[5:4] | HDMISTREAMCLK[9:8] | HDMICHARCLK[13:12] root+gate disables. */
#define DCN41_HPO_TOP_CLK_HDMI_UNMASK               0x00003333u
#define DCN41_HPO_TOP_HW_IO_EN_MASK                 0x00000001u

#define DCN41_HDMI_SE_CLK_EN_MASK                   0x00000001u
#define DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK           0x00000010u
#define DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK     0x00001000u
#define DCN41_HDMI_SE_INPUT_MUX_SRC_MASK            0x00000007u

#define DCN41_HDMI_SE_FIFO_ENABLE_MASK              0x00000001u
#define DCN41_HDMI_SE_FIFO_RESET_MASK               0x00000010u
#define DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK            0x00000100u
#define DCN41_HDMI_SE_FIFO_UNCOMP_FMT_MASK          0x00001000u
#define DCN41_HDMI_SE_FIFO_COMP_FMT_MASK            0x00010000u
#define DCN41_HDMI_SE_FIFO_RESET_DONE_MASK          0x00100000u
#define DCN41_HDMI_SE_FIFO_STREAM_ACTIVE_MASK       0x01000000u
#define DCN41_HDMI_SE_FIFO_ERROR_MASK               0x30000000u

#define DCN41_HDMI_TB_CTRL_EN_MASK                  0x00000001u
#define DCN41_HDMI_TB_CTRL_RESET_MASK               0x00000010u
#define DCN41_HDMI_TB_CTRL_RESET_DONE_MASK          0x00000100u

#define DCN41_HDMI_TB_PF_DEEP_COLOR_EN_MASK         0x00000001u
#define DCN41_HDMI_TB_PF_DEEP_COLOR_DEPTH_SHIFT     8u
#define DCN41_HDMI_TB_PF_DEEP_COLOR_DEPTH_MASK      0x00000300u
#define DCN41_HDMI_TB_PF_PIXEL_ENC_SHIFT            16u
#define DCN41_HDMI_TB_PF_PIXEL_ENC_MASK             0x00030000u
#define DCN41_HDMI_TB_PF_DSC_MODE_SHIFT             24u
#define DCN41_HDMI_TB_PF_DSC_MODE_MASK              0x03000000u

#define DCN41_HDMI_TB_PKT_MAX_PER_LINE_MASK         0x0000001Fu
#define DCN41_HDMI_TB_VBI1_GC_SEND_MASK             0x00000001u
#define DCN41_HDMI_TB_VBI1_GC_CONT_MASK             0x00000002u
#define DCN41_HDMI_TB_VBI1_ACP_SEND_MASK            0x00000100u
#define DCN41_HDMI_TB_DB_DISABLE_MASK               0x00001000u

#define DCN41_HDMI_TB_GC_AVMUTE_MASK                0x00000001u
#define DCN41_HDMI_TB_GC_AVMUTE_CONT_MASK           0x00000004u
#define DCN41_HDMI_TB_GC_DEFAULT_PHASE_MASK         0x00000010u

#define DCN41_HDMI_TB_MEM_PWR_DIS_MASK              0x00000001u
#define DCN41_HDMI_TB_MEM_PWR_FORCE_MASK            0x00000006u
#define DCN41_HDMI_TB_MEM_PWR_STATE_MASK            0x00000030u

#define DCN41_HDMI_TB_H_ACTIVE_MASK                 0x00007FFFu
#define DCN41_HDMI_TB_H_BLANK_SHIFT                 16u
#define DCN41_HDMI_TB_H_BLANK_MASK                  0x7FFF0000u

#define DCN41_HDMI_TB_MODE_BORROW_MASK              0x00000003u
#define DCN41_HDMI_TB_MODE_SKIP_FIRST_HBLANK_MASK   0x00000100u

#define DCN41_VPG4_STATUS_CONFLICT_MASK             0x00000002u
#define DCN41_VPG4_STATUS_CONFLICT_CLR_MASK         0x00000010u
#define DCN41_VPG4_MEM_LIGHT_SLEEP_DIS_MASK         0x00000001u
#define DCN41_VPG4_MEM_LIGHT_SLEEP_FORCE_MASK       0x00000010u
#define DCN41_VPG4_MEM_PWR_STATE_MASK               0x00000100u

#define DCN41_HDMI_LE_CTRL_ENABLE_MASK              0x00000001u
#define DCN41_HDMI_LE_CTRL_SOFT_RESET_MASK          0x00000010u
#define DCN41_HDMI_LE_CLK_EN_MASK                   0x00000001u
#define DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK           0x00000002u

#define DCN41_HDMI_FRL_CFG_LANE_COUNT_4_MASK        0x00000001u
#define DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK         0x00000002u
#define DCN41_HDMI_FRL_CFG_SCRAMBLER_DIS_MASK       0x00000004u
#define DCN41_HDMI_FRL_CFG_LANE_LTP_SHIFT(lane)     (16u + (lane) * 4u)
#define DCN41_HDMI_FRL_CFG_LANE_LTP_MASK(lane)      (0x0Fu << (16u + (lane) * 4u))
#define DCN41_HDMI_FRL_CFG2_RC_COMPRESS_DIS_MASK    0x02000000u

#define DCN41_HDMI_FRL_MEM_PWR_DIS_MASK             0x00000001u
#define DCN41_HDMI_FRL_MEM_PWR_FORCE_MASK           0x00000006u
#define DCN41_HDMI_FRL_MEM_PWR_STATE_MASK           0x00000030u

/* ---- Return codes ---- */
enum dcn41_frl_status {
    DCN41_FRL_OK = 0,
    DCN41_FRL_E_ARG = -1,
    DCN41_FRL_E_IO = -2,
    DCN41_FRL_E_TIMEOUT = -3,
    DCN41_FRL_E_AUDIO_BW = -4,
    DCN41_FRL_E_BORROW = -5,
    DCN41_FRL_E_MAX_BORROW = -6,
    DCN41_FRL_E_MARGIN = -7
};

enum dcn41_frl_borrow_mode {
    DCN41_FRL_BORROW_NONE = 0,
    DCN41_FRL_BORROW_FROM_ACTIVE = 1,
    DCN41_FRL_BORROW_FROM_BLANK = 2
};

enum dcn41_frl_pixel_encoding {
    DCN41_FRL_ENC_RGB444 = 0,
    DCN41_FRL_ENC_YCBCR422 = 1,
    DCN41_FRL_ENC_YCBCR444 = 2,
    DCN41_FRL_ENC_YCBCR420 = 3
};

struct dcn41_frl_rate_info {
    uint8_t  rate_code;      /* 1..6 (FRL1..FRL6) */
    uint8_t  lanes;          /* 3 or 4 */
    uint8_t  lane_gbps;      /* 3, 6, 8, 10, 12 */
    uint32_t char_clk_khz;   /* lane_gbps * 1000000 / 18 (rounded) */
    uint64_t raw_kbps;       /* lanes * lane_gbps * 1000000 */
};

struct dcn41_frl_tb_input {
    uint8_t  frl_rate_code;     /* 1..6 */
    uint32_t pixel_clock_khz;
    uint32_t h_active;
    uint32_t h_blank;
    uint8_t  bpc;               /* 8, 10, 12 */
    uint8_t  pixel_encoding;    /* enum dcn41_frl_pixel_encoding */
    uint8_t  compressed;        /* 0 = uncompressed, 1 = DSC 1.2a */
    uint8_t  dsc_slices_h;      /* 1, 2, 4, 8, 12, 16 */
    uint32_t dsc_slice_width;   /* pixels per slice */
    uint16_t dsc_bpp_x16;       /* bits per pixel * 16 (e.g. 128 = 8.0 bpp) */
    uint32_t audio_sample_hz;   /* 0 = video-only (compressed reserves 192 kHz) */
    uint8_t  audio_channels;    /* 0/2 = layout 0, >2 = layout 1 */
};

struct dcn41_frl_tb_params {
    enum dcn41_frl_status      status;
    enum dcn41_frl_borrow_mode borrow_mode;
    uint32_t h_active;
    uint32_t h_blank;
    uint32_t tb_active;          /* Uncompressed active tri-bytes */
    uint32_t tb_blank;           /* Uncompressed blank tri-bytes */
    uint32_t hc_active_target;   /* Compressed active tri-bytes (0 if uncompressed) */
    uint32_t hc_blank_target;    /* Compressed blank tri-bytes (0 if uncompressed) */
    uint32_t tb_borrowed;        /* Tri-bytes borrowed (<= 400 when OK) */
    uint32_t c_frl_line;         /* FRL characters available per line */
    uint32_t c_frl_available;    /* Payload characters per line after RS/SB/MAP overhead */
    uint32_t c_frl_payload;      /* Actual payload characters required per line */
    uint32_t audio_packets_line; /* Audio packets reserved per line */
    uint32_t blank_audio_min;    /* Minimum blank tri-bytes for audio */
};

/* Injectable MMIO callbacks matching both dcn41_dev and Garnet HdmiHw. */
struct dcn41_hdmi_frl_io {
    void     *cookie;
    uint32_t (*rd_seg)(void *cookie, uint32_t seg, uint32_t off);
    bool     (*wr_seg)(void *cookie, uint32_t seg, uint32_t off, uint32_t val);
    void     (*delay_us)(void *cookie, uint32_t us);
};

struct dcn41_hpo_hdmi_stream_cfg {
    uint32_t otg;
    uint32_t phy;
    uint8_t  bpc;               /* 8, 10, 12 */
    uint8_t  pixel_encoding;    /* enum dcn41_frl_pixel_encoding */
    uint8_t  compressed;        /* 0 or 1 */
    uint8_t  odm_combine;       /* 0 = 1:1, 1 = 2:1 ODM combine */
    struct dcn41_frl_tb_params tb;
};

struct dcn41_hpo_hdmi_reg_ref {
    uint32_t seg;
    uint32_t off;
    const char *name;
};

/* ---- Pure rate & Tri-Byte calculations ---- */
bool dcn41_hdmi_frl_rate_info(uint8_t rate_code, struct dcn41_frl_rate_info *out);

enum dcn41_frl_status dcn41_hdmi_frl_calc_tb_params(const struct dcn41_frl_tb_input *in,
                                                    struct dcn41_frl_tb_params *out);

/* Returns the full list of HPO HDMI register offsets programmed by this module
 * so unit tests can verify every register is covered by dcn41_allow_ranges.h. */
size_t dcn41_hdmi_frl_register_table(const struct dcn41_hpo_hdmi_reg_ref **out_table);

/* ---- HPO HDMI Clock, Link, Stream, and VPG4 Register Programming ---- */
int dcn41_hpo_hdmi_enable_stream_clocks(const struct dcn41_hdmi_frl_io *io,
                                        uint32_t otg);

int dcn41_hpo_hdmi_enable_char_clocks(const struct dcn41_hdmi_frl_io *io,
                                      uint32_t phy);

int dcn41_hpo_hdmi_disable_char_clocks(const struct dcn41_hdmi_frl_io *io,
                                       uint32_t phy);

int dcn41_hpo_hdmi_enable_clocks(const struct dcn41_hdmi_frl_io *io,
                                 uint32_t otg, uint32_t phy);

int dcn41_hpo_hdmi_disable_clocks(const struct dcn41_hdmi_frl_io *io,
                                  uint32_t otg, uint32_t phy);

int dcn41_hpo_hdmi_link_enable(const struct dcn41_hdmi_frl_io *io,
                               uint8_t rate_code, bool training_mode);

int dcn41_hpo_hdmi_link_set_training(const struct dcn41_hdmi_frl_io *io,
                                     uint8_t rate_code, bool training_enable,
                                     const uint8_t lane_ltp[4]);

int dcn41_hpo_hdmi_link_disable(const struct dcn41_hdmi_frl_io *io);

int dcn41_hpo_hdmi_stream_configure(const struct dcn41_hdmi_frl_io *io,
                                    const struct dcn41_hpo_hdmi_stream_cfg *cfg);

int dcn41_hpo_hdmi_stream_set_avmute(const struct dcn41_hdmi_frl_io *io, bool mute);

int dcn41_hpo_hdmi_stream_enable(const struct dcn41_hdmi_frl_io *io,
                                 const struct dcn41_hpo_hdmi_stream_cfg *cfg);

int dcn41_hpo_hdmi_stream_disable(const struct dcn41_hdmi_frl_io *io, uint32_t otg);

int dcn41_hpo_hdmi_upload_vpg4_packet(const struct dcn41_hdmi_frl_io *io,
                                      uint32_t slot,
                                      const uint8_t pkt[DCN41_HPO_HDMI_PACKET_BYTES],
                                      uint32_t line_num,
                                      bool is_emp,
                                      bool continuous);

int dcn41_hpo_hdmi_upload_vpg4_packet_ex(const struct dcn41_hdmi_frl_io *io,
                                         uint32_t slot,
                                         const uint8_t pkt[DCN41_HPO_HDMI_PACKET_BYTES],
                                         uint32_t line_num,
                                         bool is_emp,
                                         bool continuous,
                                         bool frame_update);

int dcn41_hpo_hdmi_disable_vpg4_slot(const struct dcn41_hdmi_frl_io *io, uint32_t slot);

#ifdef __cplusplus
}
#endif

#endif /* DCN41_HDMI_FRL_H */
