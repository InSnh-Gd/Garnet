/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_dcn4.c: DCN 4.01 4-pipe hardware model, AUX/DPCD/MST hub, HDMI 2.1 FRL
 * degraded-cable fallback + SCDC CED, parametric 1..8-block HF-EEODB EDID
 * generator, HPD/DPMS state machines, and hardware invariant trap checkers.
 */
#include "rdna4_dcn4.h"

#include "dcn41_hdmi_frl.h"

#include <stdio.h>
#include <string.h>

/* HPO_TOP_CLOCK_CONTROL bitfield masks for individual HPO HDMI clock roots+gates */
#define HPO_TOP_DISPCLK_UNMASK        0x00000003u
#define HPO_TOP_SOCCLK_UNMASK         0x00000030u
#define HPO_TOP_HDMISTREAMCLK_UNMASK  0x00000300u
#define HPO_TOP_HDMICHARCLK_UNMASK    0x00003000u

static bool is_seg3_hpo_hdmi_block(uint32_t off) {
    return off >= DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL &&
           off <= DCN41_SEG3_HDMI_FRL_ENC_MEM_CTRL;
}

static bool any_port_phy_frl_enabled(const rdna4_dcn4_ctx_t *ctx) {
    for (uint32_t i = 0u; i < RDNA4_DCN_MAX_PORTS; ++i) {
        if (ctx->ports[i].phy_frl_enabled) {
            return true;
        }
    }
    return false;
}

/* ---- Segment 2 Register Constants (verified against Garnet DCN pure headers) ---- */
#define SEG2_DOMAIN0_PG_CFG       0x0080u
#define SEG2_DOMAIN0_PG_STAT      0x0081u
#define SEG2_DOMAIN_STRIDE        0x0002u
#define SEG2_DOMAIN16_PG_CFG      0x0089u
#define SEG2_DOMAIN16_PG_STAT     0x008Au
#define SEG2_DMUB_INBOX0_WPTR     0x01D2u
#define SEG2_DMUB_SCRATCH17       0x01F4u

#define SEG2_COMPBUF_CTRL         0x04BAu
#define SEG2_DET0_CTRL            0x04BBu
#define SEG2_HUBP0_BASE           0x05E0u
#define SEG2_HUBP_STRIDE          0x00DCu
#define SEG2_HUBP0_TILING_CFG     0x05E7u
#define SEG2_HUBP0_MCACHE_SPLIT   0x05EAu
#define SEG2_HUBP0_CNTL           0x05F4u
#define SEG2_HUBP0_CLK_CNTL       0x05F5u
#define SEG2_HUBP0_MCACHEID_CFG   0x05FBu
#define SEG2_HUBP0_SURF_PITCH     0x0607u
#define SEG2_HUBP0_VMID_SET0      0x0609u
#define SEG2_HUBP0_PRI_ADDR_LO    0x060Au
#define SEG2_HUBP0_PRI_ADDR_HI    0x060Bu
#define SEG2_HUBP0_SURF_CTRL      0x0612u
#define SEG2_HUBP0_FLIP_CTRL      0x0613u
#define SEG2_HUBP0_EARLIEST_LO    0x061Cu
#define SEG2_HUBP0_EARLIEST_HI    0x061Du

#define SEG2_DPP0_BASE            0x0CC0u
#define SEG2_DPP_STRIDE           0x016Bu
#define SEG2_CNVC0_PIX_FMT        0x0CCFu

#define SEG2_AUX0_BASE            0x16B2u
#define SEG2_AUX_STRIDE           0x001Cu

#define SEG2_HPD0_STATUS          0x175Au
#define SEG2_HPD0_CONTROL         0x175Bu
#define SEG2_HPD_STRIDE           0x0008u

#define SEG2_DPG0_CONTROL         0x1854u
#define SEG2_DPG0_STATUS          0x185Bu
#define SEG2_DPG_STRIDE           0x005Au

#define SEG2_OPTC0_GLOBAL         0x1ACAu
#define SEG2_OPTC0_SRC_SEL        0x1ACBu
#define SEG2_OPTC0_WIDTH_CTRL     0x1ACEu
#define SEG2_OPTC0_IN_CLK         0x1AD0u
#define SEG2_ODM_STRIDE           0x0010u

#define SEG2_OTG0_BASE            0x1B2Au
#define SEG2_OTG_STRIDE           0x0080u
#define SEG2_OTG0_VTOTAL          0x1B2Fu
#define SEG2_OTG0_VTOTAL_MIN      0x1B30u
#define SEG2_OTG0_VTOTAL_MAX      0x1B31u
#define SEG2_OTG0_VTOTAL_CTRL     0x1B33u
#define SEG2_OTG0_VSYNC_A_CNTL    0x1B3Au
#define SEG2_OTG0_CONTROL         0x1B43u
#define SEG2_OTG0_STATUS          0x1B49u
#define SEG2_OTG0_FRAME_CNT       0x1B4Du
#define SEG2_OTG0_CLK_CTRL        0x1B84u
#define SEG2_OTG0_MASTER_LOCK     0x1B89u

#define SEG2_DIG0_BASE            0x2068u
#define SEG2_DIG_STRIDE           0x0124u
#define SEG2_DIG0_FIFO_CTRL0      0x209Bu
#define SEG2_DIG0_HDMI_CTRL       0x209Eu
#define SEG2_DIG0_BE_EN_CNTL      0x20BDu
#define SEG2_DP0_VID_STREAM_CNTL  0x2122u

#define SEG2_DSC0_BASE            0x3000u
#define SEG2_DSC_STRIDE           0x005Cu
#define SEG2_DSC_REL_TOP_CTRL     0x0000u
#define SEG2_DSC_REL_PPS_CONFIG2  0x0014u

/* Segment 3 Register Constants */
#define SEG3_MPCC0_BASE           0x0000u
#define SEG3_MPCC_STRIDE          0x0015u
#define SEG3_MPCC0_TOP_SEL        0x0000u
#define SEG3_MPCC0_MEM_PWR        0x000Du
#define SEG3_MPCC0_STATUS         0x000Eu

#define SEG3_OGAM0_BASE           0x007Eu
#define SEG3_OGAM_STRIDE          0x005Eu
#define SEG3_OGAM_REL_CONTROL     0x0000u
#define SEG3_OGAM_REL_LUT_INDEX   0x0001u
#define SEG3_OGAM_REL_LUT_DATA    0x0002u
#define SEG3_OGAM_REL_LUT_CTRL    0x0003u

#define SEG3_MPC_OUT0_MUX         0x02F2u
#define SEG3_MPC_OUT_STRIDE       0x0004u

/* ---- EDID Checksum & Parametric 1..8-Block HF-EEODB Generator ---- */
bool rdna4_dcn4_edid_block_checksum_ok(const uint8_t *block128) {
    if (!block128) return false;
    uint8_t sum = 0u;
    for (size_t i = 0u; i < 128u; ++i) {
        sum = (uint8_t)(sum + block128[i]);
    }
    return sum == 0u;
}

static void finalize_edid_block(uint8_t *blk, bool corrupt_checksum) {
    blk[127] = 0u;
    uint8_t sum = 0u;
    for (size_t i = 0u; i < 127u; ++i) {
        sum = (uint8_t)(sum + blk[i]);
    }
    blk[127] = (uint8_t)(0u - sum);
    if (corrupt_checksum) {
        blk[127] ^= 0x5Au;
    }
}

static void encode_dtd(uint8_t *dtd, uint32_t pclk_khz, uint32_t hactive,
                       uint32_t hblank, uint32_t vactive, uint32_t vblank) {
    memset(dtd, 0, 18u);
    uint32_t pclk_10khz = pclk_khz / 10u;
    if (pclk_10khz > 0xFFFFu) pclk_10khz = 0xFFFFu;
    if (pclk_10khz == 0u) pclk_10khz = 14850u;
    const uint32_t ha = (hactive > 4095u) ? 4095u : hactive;
    const uint32_t hb = (hblank > 4095u) ? 4095u : hblank;
    const uint32_t va = (vactive > 4095u) ? 4095u : vactive;
    const uint32_t vb = (vblank > 4095u) ? 4095u : vblank;

    dtd[0]  = (uint8_t)(pclk_10khz & 0xFFu);
    dtd[1]  = (uint8_t)((pclk_10khz >> 8) & 0xFFu);
    dtd[2]  = (uint8_t)(ha & 0xFFu);
    dtd[3]  = (uint8_t)(hb & 0xFFu);
    dtd[4]  = (uint8_t)(((ha >> 8) << 4) | ((hb >> 8) & 0xFu));
    dtd[5]  = (uint8_t)(va & 0xFFu);
    dtd[6]  = (uint8_t)(vb & 0xFFu);
    dtd[7]  = (uint8_t)(((va >> 8) << 4) | ((vb >> 8) & 0xFu));
    dtd[8]  = 48u;  /* HFP */
    dtd[9]  = 32u;  /* HSync */
    dtd[10] = 0x35u;/* VFP=3, VSync=5 */
    dtd[11] = 0x00u;
    dtd[12] = 0x58u;/* H image size mm */
    dtd[13] = 0x45u;/* V image size mm */
    dtd[14] = 0x21u;
    dtd[17] = 0x1Eu;/* Digital separate sync +H +V */
}

size_t rdna4_dcn4_generate_edid(const rdna4_edid_spec_t *spec, uint8_t *out_buf, size_t cap) {
    if (!spec || !out_buf || cap < 128u) return 0u;
    uint8_t blocks = spec->total_blocks;
    if (blocks == 0u) {
        blocks = (spec->width > 4095u || spec->height > 4095u) ? 3u : 1u;
    } else if ((spec->width > 4095u || spec->height > 4095u) && blocks < 3u && cap >= 384u) {
        blocks = 3u;
    }
    if (blocks > RDNA4_DCN_EDID_MAX_BLOCKS) blocks = RDNA4_DCN_EDID_MAX_BLOCKS;
    const size_t full_bytes = (size_t)blocks * 128u;
    if (cap < full_bytes) return 0u;

    memset(out_buf, 0, full_bytes);

    /* ---- Block 0: VESA EDID 1.4 Base Block ---- */
    uint8_t *b0 = out_buf;
    static const uint8_t kEdidHdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    memcpy(b0, kEdidHdr, 8u);
    b0[8]  = (uint8_t)((spec->mfg_id >> 8) & 0xFFu);
    b0[9]  = (uint8_t)(spec->mfg_id & 0xFFu);
    b0[10] = (uint8_t)(spec->product_code & 0xFFu);
    b0[11] = (uint8_t)((spec->product_code >> 8) & 0xFFu);
    b0[12] = (uint8_t)(spec->serial_number & 0xFFu);
    b0[13] = (uint8_t)((spec->serial_number >> 8) & 0xFFu);
    b0[14] = (uint8_t)((spec->serial_number >> 16) & 0xFFu);
    b0[15] = (uint8_t)((spec->serial_number >> 24) & 0xFFu);
    b0[16] = 12u; /* Week */
    b0[17] = 36u; /* Year 2026 */
    b0[18] = 1u;  /* EDID 1.4 */
    b0[19] = 4u;
    /* Video input: Digital + color bit depth (8bpc=2, 10bpc=3, 12bpc=4) + DP/HDMI */
    uint8_t bpc_bits = 0x20u;
    if (spec->bpc >= 12u) {
        bpc_bits = 0x40u;
    } else if (spec->bpc >= 10u) {
        bpc_bits = 0x30u;
    }
    b0[20] = (uint8_t)(0x80u | bpc_bits | 0x05u);
    b0[21] = 60u; /* 60 cm */
    b0[22] = 34u; /* 34 cm */
    b0[23] = 120u;/* Gamma 2.2 */
    b0[24] = 0x2Au;/* RGB444 + preferred timing + continuous freq */

    /* Descriptor 0 (0x36): Primary Detailed Timing */
    const uint32_t hblank = spec->hblank ? spec->hblank : 160u;
    const uint32_t vblank = spec->vblank ? spec->vblank : 60u;
    uint32_t pclk = spec->pixel_clock_khz;
    if (pclk == 0u) {
        const uint64_t ht = (uint64_t)spec->width + hblank;
        const uint64_t vt = (uint64_t)spec->height + vblank;
        pclk = (uint32_t)((ht * vt * (spec->refresh_hz ? spec->refresh_hz : 60u)) / 1000ULL);
    }
    encode_dtd(b0 + 54u, pclk, spec->width, hblank, spec->height, vblank);

    /* Descriptor 1 (0x48): Display Range Limits (0xFD) for VRR (clamped safely to uint8_t) */
    const uint32_t eff_refresh = spec->refresh_hz ? spec->refresh_hz : 60u;
    const uint8_t refresh_u8 = (eff_refresh > 255u) ? 255u : (uint8_t)eff_refresh;
    const uint8_t vrr_min_u8 = spec->vrr_min_hz ? spec->vrr_min_hz : 48u;
    const uint8_t vrr_max_u8 = spec->vrr_max_hz ? spec->vrr_max_hz : refresh_u8;
    const uint32_t max_pclk_10m = (pclk + 9999u) / 10000u;
    uint8_t *d1 = b0 + 72u;
    d1[3] = 0xFDu;
    d1[5] = spec->vrr ? vrr_min_u8 : (refresh_u8 < 60u ? refresh_u8 : 60u);
    d1[6] = spec->vrr ? vrr_max_u8 : (refresh_u8 > 60u ? refresh_u8 : 60u);
    d1[7] = 30u;   /* Min H kHz */
    d1[8] = 255u;  /* Max H kHz */
    d1[9] = (max_pclk_10m > 255u) ? 255u : (max_pclk_10m > 120u ? (uint8_t)max_pclk_10m : 120u);
    d1[10] = 0x01u;

    /* Descriptor 2 (0x5A): Monitor Name (0xFC) */
    uint8_t *d2 = b0 + 90u;
    d2[3] = 0xFCu;
    const char *mname = spec->monitor_name ? spec->monitor_name : "GARNET-VIRT";
    for (size_t i = 0u; i < 13u; ++i) {
        if (mname[i] != '\0') {
            d2[5u + i] = (uint8_t)mname[i];
        } else {
            d2[5u + i] = 0x0Au;
            for (size_t j = i + 1u; j < 13u; ++j) d2[5u + j] = 0x20u;
            break;
        }
    }

    /* Extension block count at byte 126:
     * When using HF-EEODB (> 2 blocks), byte 126 is set to 1 (or blocks-1) and
     * CTA-861 Block 1 carries the HF-EEODB extended data block with total extension count. */
    b0[126] = (blocks > 2u) ? 1u : (uint8_t)(blocks - 1u);
    finalize_edid_block(b0, spec->corrupt_mode == RDNA4_EDID_BAD_CHECKSUM_BLOCK0);

    /* ---- Block 1: CTA-861 Extension Block (with HF-EEODB, HF-VSDB, HDR10, FreeSync) ---- */
    if (blocks >= 2u) {
        uint8_t *b1 = out_buf + 128u;
        b1[0] = 0x02u; /* CTA-861 tag */
        b1[1] = 0x03u; /* Revision 3 */
        b1[3] = 0x41u; /* Basic audio + 1 native DTD */
        size_t pos = 4u;

        /* 1. HF-EEODB (HDMI Forum EDID Extension Override Data Block) MUST be first when blocks > 2 */
        if (blocks > 2u) {
            b1[pos++] = (uint8_t)((7u << 5) | 2u); /* Extended tag (7), length=2 */
            b1[pos++] = 0x78u;                     /* HF-EEODB ext tag = 0x78 */
            b1[pos++] = (uint8_t)(blocks - 1u);    /* Total extension blocks (2..7) */
        }

        /* 2. HDMI Forum VSDB (OUI C4-5D-D8): FRL rate + VRR + DSC 1.2 */
        if (spec->max_frl_rate != RDNA4_FRL_NONE || spec->vrr || spec->dsc_12) {
            const uint8_t len = 11u;
            b1[pos++] = (uint8_t)((3u << 5) | len); /* Vendor-Specific Data Block */
            b1[pos++] = 0xD8u; b1[pos++] = 0x5Du; b1[pos++] = 0xC4u; /* OUI */
            b1[pos++] = 1u;    /* Version 1 */
            b1[pos++] = 120u;  /* Max TMDS Char Rate / 5 = 600 MHz */
            b1[pos++] = 0x80u; /* SCDC_Present */
            b1[pos++] = (uint8_t)((((uint8_t)spec->max_frl_rate) & 0x0Fu) << 4);
            b1[pos++] = spec->vrr ? 0x20u : 0x00u; /* FVA / VRR */
            b1[pos++] = spec->vrr ? vrr_min_u8 : 0u;
            b1[pos++] = spec->vrr ? vrr_max_u8 : 0u;
            b1[pos++] = spec->dsc_12 ? 0x80u : 0x00u; /* DSC 1.2 */
        }

        /* 3. AMD FreeSync VSDB (OUI 00-00-1A) when VRR enabled */
        if (spec->vrr) {
            b1[pos++] = (uint8_t)((3u << 5) | 8u);
            b1[pos++] = 0x1Au; b1[pos++] = 0x00u; b1[pos++] = 0x00u;
            b1[pos++] = 0x01u; /* Version 1 */
            b1[pos++] = 0x01u; /* Flags */
            b1[pos++] = vrr_min_u8;
            b1[pos++] = vrr_max_u8;
            b1[pos++] = 0x00u;
        }

        /* 4. CTA-861 HDR Static Metadata Data Block (Ext tag 0x06) */
        if (spec->hdr10) {
            b1[pos++] = (uint8_t)((7u << 5) | 6u);
            b1[pos++] = 0x06u; /* HDR Static Metadata */
            b1[pos++] = 0x07u; /* SDR + HDR + SMPTE ST 2084 (PQ) */
            b1[pos++] = 0x01u; /* Static Metadata Type 1 */
            b1[pos++] = 128u;  /* Max Luminance (~1000 nits) */
            b1[pos++] = 100u;  /* Max Frame-Avg */
            b1[pos++] = 10u;   /* Min Luminance */
        }

        b1[2] = (uint8_t)pos; /* DTD offset */
        if (pos + 18u <= 127u) {
            encode_dtd(b1 + pos, pclk, spec->width, hblank, spec->height, vblank);
        }
        finalize_edid_block(b1, (blocks == 2u) &&
                                (spec->corrupt_mode == RDNA4_EDID_BAD_CHECKSUM_LAST_BLOCK));
    }

    /* ---- Blocks 2..7: DisplayID v2.0 Extension Blocks (for >4095px widths like 5120x1440 / 5K) ---- */
    for (uint8_t blk = 2u; blk < blocks; ++blk) {
        uint8_t *bx = out_buf + (size_t)blk * 128u;
        bx[0] = 0x70u; /* DisplayID extension tag */
        bx[1] = 0x20u; /* DisplayID 2.0 */
        bx[2] = 23u;   /* Section payload length */
        bx[3] = 0x02u; /* Standalone display product */
        bx[4] = 0x00u; /* Extension count */

        /* Type VII Detailed Timing block (tag 0x22, len=20) for full 24-bit pixel clock & 16-bit W/H */
        bx[5] = 0x22u;
        bx[6] = 0x00u;
        bx[7] = 20u;
        const uint32_t pclk_minus1 = (pclk > 0u) ? (pclk - 1u) : 0u;
        bx[8]  = (uint8_t)(pclk_minus1 & 0xFFu);
        bx[9]  = (uint8_t)((pclk_minus1 >> 8) & 0xFFu);
        bx[10] = (uint8_t)((pclk_minus1 >> 16) & 0xFFu);
        bx[11] = 0x80u; /* Preferred */
        const uint16_t ha = (uint16_t)(spec->width > 0u ? spec->width - 1u : 0u);
        const uint16_t hb = (uint16_t)(hblank > 0u ? hblank - 1u : 0u);
        const uint16_t va = (uint16_t)(spec->height > 0u ? spec->height - 1u : 0u);
        const uint16_t vb = (uint16_t)(vblank > 0u ? vblank - 1u : 0u);
        bx[12] = (uint8_t)(ha & 0xFFu); bx[13] = (uint8_t)(ha >> 8);
        bx[14] = (uint8_t)(hb & 0xFFu); bx[15] = (uint8_t)(hb >> 8);
        bx[16] = 47u; bx[17] = 0u;      /* HFP-1 */
        bx[18] = 31u; bx[19] = 0u;      /* HSW-1 */
        bx[20] = (uint8_t)(va & 0xFFu); bx[21] = (uint8_t)(va >> 8);
        bx[22] = (uint8_t)(vb & 0xFFu); bx[23] = (uint8_t)(vb >> 8);
        bx[24] = 2u;  bx[25] = 0u;      /* VFP-1 */
        bx[26] = 4u;  bx[27] = 0u;      /* VSW-1 */

        /* DisplayID inner checksum */
        uint8_t dsum = 0u;
        for (size_t i = 1u; i < 28u; ++i) dsum = (uint8_t)(dsum + bx[i]);
        bx[28] = (uint8_t)(0u - dsum);

        const bool bad_last = (blk + 1u == blocks) &&
                              (spec->corrupt_mode == RDNA4_EDID_BAD_CHECKSUM_LAST_BLOCK);
        finalize_edid_block(bx, bad_last);
    }

    if (spec->corrupt_mode == RDNA4_EDID_TRUNCATED_BLOCK && full_bytes >= 128u) {
        return full_bytes - 37u; /* Intentionally truncated non-128B multiple */
    }
    return full_bytes;
}

/* ---- Helpers ---- */
static void init_default_dpcd(rdna4_dcn_port_t *pt, const rdna4_edid_spec_t *edid_spec) {
    memset(pt->dpcd, 0, sizeof(pt->dpcd));
    pt->dpcd[0x0000] = 0x14u; /* DP 1.4 */
    pt->dpcd[0x0001] = 0x1Eu; /* HBR3 (8.1 Gbps) */
    pt->dpcd[0x0002] = 0xC4u; /* 4 lanes, TPS3 + enhanced framing */
    pt->dpcd[0x0003] = 0x01u; /* Max downspread */
    pt->dpcd[0x0007] = (edid_spec && edid_spec->vrr) ? 0x40u : 0x00u; /* MSA_TIMING_PAR_IGNORE_EN */
    pt->dpcd[0x0021] = (pt->kind == RDNA4_PORT_DP_MST) ? 0x01u : 0x00u; /* MSTM_CAP */
    if (edid_spec && edid_spec->dsc_12) {
        pt->dpcd[0x0060] = 0x01u; /* DSC_SUPPORT */
        pt->dpcd[0x0061] = 0x12u; /* DSC 1.2 */
        pt->dpcd[0x0064] = 0x08u; /* 4 slices per line */
        pt->dpcd[0x0090] = 0x01u; /* FEC_CAPABLE */
    }
    /* Link status registers: CR/EQ/Symbol lock + Interlane align when trained */
    pt->dpcd[0x0100] = 0x1Eu;
    pt->dpcd[0x0101] = 0x84u;
    pt->dpcd[0x0200] = 0x01u; /* Sink count = 1 */
    pt->dpcd[0x0202] = 0x77u; /* Lanes 0/1 CR+EQ+SL */
    pt->dpcd[0x0203] = 0x77u; /* Lanes 2/3 CR+EQ+SL */
    pt->dpcd[0x0204] = 0x01u; /* INTERLANE_ALIGN_DONE */
    pt->dpcd[0x0600] = 0x01u; /* D0 active */
    if (edid_spec && edid_spec->vrr) {
        pt->dpcd[0x2214] = 0x01u; /* ADAPTIVE_SYNC_SDP_SUPPORTED */
    }
}

static void scdc_update_ced_checksum(rdna4_hdmi_scdc_state_t *scdc) {
    /* SCDC 0x50..0x55: per-channel 15-bit error count + bit 15 valid; 0x56 = 8-bit sum checksum */
    for (uint32_t ch = 0u; ch < 3u; ++ch) {
        const uint16_t v = (uint16_t)((scdc->ced_errors[ch] & 0x7FFFu) | 0x8000u);
        scdc->regs[0x50u + ch * 2u]      = (uint8_t)(v & 0xFFu);
        scdc->regs[0x50u + ch * 2u + 1u] = (uint8_t)((v >> 8) & 0xFFu);
    }
    uint8_t sum = 0u;
    for (uint32_t r = 0x50u; r <= 0x55u; ++r) {
        sum = (uint8_t)(sum + scdc->regs[r]);
    }
    scdc->regs[0x56u] = (uint8_t)(0u - sum);
}

static void init_default_scdc(rdna4_dcn_port_t *pt, rdna4_frl_rate_t cable_max) {
    rdna4_hdmi_scdc_state_t *s = &pt->scdc;
    memset(s, 0, sizeof(*s));
    s->max_cable_frl_rate = cable_max;
    s->regs[0x01u] = 0x01u; /* Sink Version 1 */
    s->regs[0x40u] = (cable_max != RDNA4_FRL_NONE) ? 0x4Fu : 0x0Fu; /* FLT_ready[6] + Clock/Ch0..2 lock */
    scdc_update_ced_checksum(s);
}

void rdna4_dcn4_init(rdna4_dcn4_ctx_t *ctx,
                     const rdna4_sku_profile_t *sku,
                     rdna4_psp_smu_ctx_t *psp_smu,
                     rdna4_trap_log_t *traps,
                     const rdna4_host_dma_ops_t *host_ops) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->sku = sku;
    ctx->psp_smu = psp_smu;
    ctx->traps = traps;
    if (host_ops) {
        ctx->host_ops = *host_ops;
    }
    ctx->strict_det_check = true;
    rdna4_dcn4_reset(ctx, false);
}

void rdna4_dcn4_bind_gmc(rdna4_dcn4_ctx_t *ctx, rdna4_gmc_iommu_ctx_t *gmc) {
    if (!ctx) return;
    ctx->gmc = gmc;
}

void rdna4_dcn4_reset(rdna4_dcn4_ctx_t *ctx, bool preserve_sinks) {
    if (!ctx) return;
    memset(ctx->seg1, 0, sizeof(ctx->seg1));
    memset(ctx->seg2, 0, sizeof(ctx->seg2));
    memset(ctx->seg3, 0, sizeof(ctx->seg3));

    /* UEFI GOP default CRB state: COMPBUF=4 segments, DET0=3 segments, DET1..3=0 */
    ctx->compbuf_programmed_segs = 4u;
    ctx->compbuf_current_segs = 4u;
    ctx->compbuf_config_error = false;
    ctx->seg2[SEG2_COMPBUF_CTRL] = (4u << 8) | 4u;

    for (uint32_t p = 0u; p < RDNA4_DCN_MAX_PIPES; ++p) {
        rdna4_dcn_pipe_t *pipe = &ctx->pipes[p];
        memset(pipe, 0, sizeof(*pipe));
        /* At power-on / UEFI handoff: DOMAIN0 powered ON, DOMAIN1..3 power-gated OFF! */
        pipe->domain_powered = (p == 0u);
        pipe->dsc_domain_powered = false;
        pipe->bound_port = p;
        pipe->hubp_blanked = (p != 0u);
        pipe->pixel_format = RDNA4_PIXFMT_ARGB8888;
        pipe->det_programmed_segs = (p == 0u) ? 3u : 0u;
        pipe->det_current_segs = (p == 0u) ? 3u : 0u;
        pipe->mcache_id_config = 0xFFFFFFFFu;
        pipe->mcache_split_coord = 0xFFFFFFFFu;
        ctx->seg2[SEG2_HUBP0_MCACHEID_CFG + p * SEG2_HUBP_STRIDE] = 0xFFFFFFFFu;
        ctx->seg2[SEG2_HUBP0_MCACHE_SPLIT + p * SEG2_HUBP_STRIDE] = 0xFFFFFFFFu;

        ctx->seg2[SEG2_DOMAIN0_PG_STAT + p * SEG2_DOMAIN_STRIDE] =
            pipe->domain_powered ? 0x00000000u : 0x80000000u; /* PGFSM_PWR_STATUS[31:30]: 0=ON, 2=OFF */
        ctx->seg2[SEG2_DOMAIN16_PG_STAT + p * SEG2_DOMAIN_STRIDE] = 0x80000000u;
        ctx->seg2[SEG2_DET0_CTRL + p] = (pipe->det_current_segs << 8) | pipe->det_programmed_segs;
        ctx->seg2[SEG2_OTG0_STATUS + p * SEG2_OTG_STRIDE] = 0x00000002u; /* V_ACTIVE_DISP */
        ctx->seg3[SEG3_MPCC0_STATUS + p * SEG3_MPCC_STRIDE] = (p == 0u) ? 0u : 5u;
        ctx->seg3[SEG3_MPC_OUT0_MUX + p * SEG3_MPC_OUT_STRIDE] = (p == 0u) ? 0x00004100u : 0x0000400Fu;
    }

    for (uint32_t i = 0u; i < RDNA4_DCN_MAX_PORTS; ++i) {
        rdna4_dcn_port_t *pt = &ctx->ports[i];
        if (!preserve_sinks) {
            memset(pt, 0, sizeof(*pt));
        } else {
            /* S3 reset drops trained links and resets controller registers, keeping physical cables */
            pt->link_trained = false;
            pt->phy_frl_enabled = false;
            pt->dpms_d3 = false;
            pt->scdc.frl_trained = false;
            pt->scdc.active_frl_rate = RDNA4_FRL_NONE;
            pt->aux_arb_ctl = 0u;
            pt->aux_sw_ctl = 0u;
            pt->aux_sw_status = 0u;
            pt->hpd_int_status = pt->connected ? 0x00000012u : 0x00000000u;
        }
        /* AUX_CONTROL: enabled (bit 0) + HPD_SEL [22:20] = port index */
        pt->aux_ctl = 0x00000001u | ((i & 7u) << 20);
        ctx->seg2[SEG2_AUX0_BASE + i * SEG2_AUX_STRIDE + 0u] = pt->aux_ctl;
        ctx->seg2[SEG2_HPD0_STATUS + i * SEG2_HPD_STRIDE] = pt->hpd_int_status;
    }
}

/* ---- Sink Attachment & Hotplug ---- */
bool rdna4_dcn4_attach_sink(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                            rdna4_port_kind_t kind, const rdna4_edid_spec_t *edid_spec,
                            rdna4_frl_rate_t cable_max_frl) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS) return false;
    rdna4_dcn_port_t *pt = &ctx->ports[port];
    memset(pt, 0, sizeof(*pt));
    pt->kind = kind;
    pt->connected = (kind != RDNA4_PORT_NONE);
    pt->aux_ctl = 0x00000001u | ((port & 7u) << 20);

    if (edid_spec) {
        pt->edid_len = rdna4_dcn4_generate_edid(edid_spec, pt->edid, sizeof(pt->edid));
        pt->dsc_enabled = edid_spec->dsc_12;
        pt->hdr10_enabled = edid_spec->hdr10;
    }
    if (kind == RDNA4_PORT_DP_SST || kind == RDNA4_PORT_DP_MST) {
        init_default_dpcd(pt, edid_spec);
        pt->dp_link_rate_code = 0x1Eu;
        pt->dp_lane_count = 4u;
    } else if (kind == RDNA4_PORT_HDMI_TMDS || kind == RDNA4_PORT_HDMI_FRL) {
        init_default_scdc(pt, cable_max_frl);
    }

    pt->hpd_int_status = pt->connected ? 0x00000012u : 0x00000000u; /* SENSE | SENSE_DELAYED */
    ctx->seg2[SEG2_AUX0_BASE + port * SEG2_AUX_STRIDE + 0u] = pt->aux_ctl;
    ctx->seg2[SEG2_HPD0_STATUS + port * SEG2_HPD_STRIDE] = pt->hpd_int_status;
    return true;
}

bool rdna4_dcn4_attach_mst_sink(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                                uint32_t mst_idx, const rdna4_edid_spec_t *edid_spec,
                                uint16_t pbn) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS || mst_idx >= RDNA4_DCN_MST_MAX_SINKS) return false;
    rdna4_dcn_port_t *pt = &ctx->ports[port];
    if (pt->kind != RDNA4_PORT_DP_MST) return false;

    rdna4_mst_sink_t *ms = &pt->mst_sinks[mst_idx];
    memset(ms, 0, sizeof(*ms));
    ms->connected = true;
    ms->port_num = (uint8_t)(mst_idx + 1u);
    ms->full_pbn = pbn ? pbn : 2560u;
    ms->avail_pbn = ms->full_pbn;
    if (edid_spec) {
        ms->edid_len = rdna4_dcn4_generate_edid(edid_spec, ms->edid, sizeof(ms->edid));
    }
    if (mst_idx + 1u > pt->mst_sink_count) {
        pt->mst_sink_count = mst_idx + 1u;
    }
    pt->dpcd[0x0021] = 0x01u; /* MSTM_CAP */
    pt->dpcd[0x0200] = (uint8_t)(pt->mst_sink_count & 0x3Fu);
    return true;
}

bool rdna4_dcn4_mst_allocate_vcpi(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                                  uint32_t mst_idx, uint8_t vcpi, uint8_t slots) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS || mst_idx >= RDNA4_DCN_MST_MAX_SINKS) return false;
    if (vcpi == 0u || slots == 0u || slots > 63u) return false;
    rdna4_dcn_port_t *pt = &ctx->ports[port];
    if (pt->kind != RDNA4_PORT_DP_MST || !pt->mst_sinks[mst_idx].connected) return false;

    /* Find contiguous free MTP time slots (1..63; slot 0 is MTP header) */
    uint32_t used = 0u;
    for (uint32_t s = 1u; s < 64u; ++s) {
        if (pt->mst_vcpi_slots[s] != 0u) used++;
    }
    if (used + slots > 63u) return false;

    uint32_t placed = 0u;
    for (uint32_t s = 1u; s < 64u && placed < slots; ++s) {
        if (pt->mst_vcpi_slots[s] == 0u) {
            pt->mst_vcpi_slots[s] = vcpi;
            placed++;
        }
    }
    pt->mst_sinks[mst_idx].vcpi = vcpi;
    pt->mst_enabled = true;
    pt->dpcd[0x0111] = 0x07u; /* MST_EN | UP_REQ_EN | UP_IS_SRC */
    pt->dpcd[0x02C0] = 0x01u; /* PAYLOAD_TABLE_UPDATED */
    return true;
}

void rdna4_dcn4_hotplug(rdna4_dcn4_ctx_t *ctx, uint32_t port, bool connected, bool short_irq) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS) return;
    rdna4_dcn_port_t *pt = &ctx->ports[port];
    pt->connected = connected;
    if (!connected) {
        pt->link_trained = false;
        pt->phy_frl_enabled = false;
        pt->scdc.frl_trained = false;
        pt->hpd_int_status = 0x00000001u; /* DC_HPD_INT_STATUS latched, SENSE=0 */
    } else if (short_irq) {
        pt->hpd_int_status = 0x00000112u; /* RX_INT_STATUS[8] | SENSE[1] | SENSE_DELAYED[4] */
    } else {
        pt->hpd_int_status = 0x00000013u; /* INT_STATUS[0] | SENSE[1] | SENSE_DELAYED[4] */
    }
    pt->hpd_events++;
    ctx->seg2[SEG2_HPD0_STATUS + port * SEG2_HPD_STRIDE] = pt->hpd_int_status;

    if (ctx->host_ops.raise_irq) {
        ctx->host_ops.raise_irq(ctx->host_ops.ctx, 0u, port, RDNA4_IRQ_SRC_HPD);
    }
}

void rdna4_dcn4_set_link_trained(rdna4_dcn4_ctx_t *ctx, uint32_t port, bool trained,
                                 uint8_t dp_rate_code, uint8_t dp_lanes) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS) return;
    rdna4_dcn_port_t *pt = &ctx->ports[port];
    pt->link_trained = trained;
    if (dp_rate_code != 0u) {
        pt->dp_link_rate_code = dp_rate_code;
        pt->dpcd[0x0100] = dp_rate_code;
    }
    if (dp_lanes != 0u) {
        pt->dp_lane_count = dp_lanes;
        pt->dpcd[0x0101] = (uint8_t)(0x80u | dp_lanes);
    }
    pt->dpcd[0x0202] = trained ? 0x77u : 0x00u;
    pt->dpcd[0x0203] = trained ? 0x77u : 0x00u;
    pt->dpcd[0x0204] = trained ? 0x01u : 0x00u;
}

/* ---- HDMI 2.1 SCDC & Degraded-Cable FRL Link Training ---- */
bool rdna4_dcn4_set_phy_frl_enabled(rdna4_dcn4_ctx_t *ctx, uint32_t port, bool enabled) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS) return false;
    if (enabled) {
        for (uint32_t other = 0u; other < RDNA4_DCN_MAX_PORTS; ++other) {
            if (other != port && ctx->ports[other].phy_frl_enabled) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "HPO HDMI FRL budget exceeded: PHY%u requested FRL while PHY%u holds HPO_HDMI0",
                         port, other);
                rdna4_trap_record_push(
                    ctx->traps, RDNA4_TRAP_HPO_FRL_BUDGET, true,
                    (port << 4) | other,
                    RDNA4_DMU_SEG2_BASE + DCN41_SEG2_PHY_MUX0_CONTROL + port * DCN41_SEG2_PHY_MUX_STRIDE,
                    other, "dcn4/hpo-budget", msg);
                return false;
            }
        }
    } else {
        const uint32_t char_cntl = ctx->seg2[DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL];
        const uint32_t char_phy =
            (char_cntl & DCN41_HDMICHARCLK0_SRC_SEL_MASK) >> DCN41_HDMICHARCLK0_SRC_SEL_SHIFT;
        if ((char_cntl & DCN41_HDMICHARCLK0_EN_MASK) != 0u && char_phy == port) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "Fatal clock-order: PHY%u FRL disabled while HDMICHARCLK0_EN=1", port);
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                   port, RDNA4_DMU_SEG2_BASE + DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL,
                                   char_cntl, "dcn4/hpo-clk", msg);
            ctx->ports[port].phy_frl_enabled = false;
            return false;
        }
        const uint32_t physym_cntl = ctx->seg2[DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + port];
        const uint32_t physym_src =
            (physym_cntl & DCN41_PHYSYMCLK_SRC_SEL_MASK) >> DCN41_PHYSYMCLK_SRC_SEL_SHIFT;
        if (physym_src == DCN41_PHYSYMCLK_SRC_PHYD18CLK) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "Fatal clock-order: PHY%u FRL disabled while PHY%uSYMCLK muxed to PHYD18CLK",
                     port, port);
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                   port,
                                   RDNA4_DMU_SEG2_BASE + DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + port,
                                   physym_cntl, "dcn4/hpo-clk", msg);
            ctx->ports[port].phy_frl_enabled = false;
            return false;
        }
        const uint32_t phy_mux_off = DCN41_SEG2_PHY_MUX0_CONTROL + port * DCN41_SEG2_PHY_MUX_STRIDE;
        const uint32_t phy_mux_val = ctx->seg2[phy_mux_off];
        if ((phy_mux_val & DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "Fatal clock-order: PHY%u FRL disabled while PHY_MUX%u routed to HDMI_FRL",
                     port, port);
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                   port, RDNA4_DMU_SEG2_BASE + phy_mux_off,
                                   phy_mux_val, "dcn4/hpo-clk", msg);
            ctx->ports[port].phy_frl_enabled = false;
            return false;
        }
    }
    ctx->ports[port].phy_frl_enabled = enabled;
    return true;
}

bool rdna4_dcn4_scdc_read(rdna4_dcn4_ctx_t *ctx, uint32_t port, uint8_t offset, uint8_t *out_val) {
    if (!ctx || !out_val || port >= RDNA4_DCN_MAX_PORTS) return false;
    const rdna4_dcn_port_t *pt = &ctx->ports[port];
    if (!pt->connected || (pt->kind != RDNA4_PORT_HDMI_TMDS && pt->kind != RDNA4_PORT_HDMI_FRL)) {
        return false;
    }
    *out_val = pt->scdc.regs[offset];
    return true;
}

bool rdna4_dcn4_scdc_write(rdna4_dcn4_ctx_t *ctx, uint32_t port, uint8_t offset, uint8_t val) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS) return false;
    rdna4_dcn_port_t *pt = &ctx->ports[port];
    if (!pt->connected || (pt->kind != RDNA4_PORT_HDMI_TMDS && pt->kind != RDNA4_PORT_HDMI_FRL)) {
        return false;
    }
    rdna4_hdmi_scdc_state_t *s = &pt->scdc;

    if (offset == 0x10u) { /* UpdateFlags0: W1C */
        s->regs[0x10u] &= (uint8_t)(~val);
        return true;
    }
    if (offset == 0x20u) { /* TMDS_Config */
        s->regs[0x20u] = val;
        s->tmds_scrambling_en = (val & 0x01u) != 0u;
        s->tmds_clk_ratio_40 = (val & 0x02u) != 0u;
        if (s->active_frl_rate == RDNA4_FRL_NONE) {
            pt->link_trained = true;
        }
        return true;
    }
    if (offset == 0x31u) { /* Config_1: FRL_Rate[3:0] + FFE_Levels[7:4] */
        s->regs[0x31u] = val;
        const rdna4_frl_rate_t req = (rdna4_frl_rate_t)(val & 0x0Fu);
        s->training_attempts++;
        if (req == RDNA4_FRL_NONE) {
            /* Explicitly fallback to TMDS */
            s->active_frl_rate = RDNA4_FRL_NONE;
            s->frl_trained = false;
            pt->link_trained = true;
            s->regs[0x10u] &= (uint8_t)(~0x30u);
            s->regs[0x41u] = 0x00u;
            s->regs[0x42u] = 0x00u;
        } else if (req > s->max_cable_frl_rate) {
            /* Degraded cable cannot sustain requested FRL rate -> signal LTP 0xF (Rate Drop)! */
            s->rate_drop_count++;
            s->frl_trained = false;
            s->regs[0x10u] |= 0x20u; /* FLT_update */
            s->regs[0x41u] = 0xFFu;  /* Lane0=0xF, Lane1=0xF */
            s->regs[0x42u] = 0xFFu;  /* Lane2=0xF, Lane3=0xF */
        } else {
            /* Link training passed at requested FRL rate -> LTS:P FRL_start */
            s->active_frl_rate = req;
            s->frl_trained = true;
            pt->link_trained = true;
            s->regs[0x10u] |= 0x10u; /* FRL_start */
            s->regs[0x10u] &= (uint8_t)(~0x20u);
            s->regs[0x41u] = 0x00u;  /* LTP pass */
            s->regs[0x42u] = 0x00u;
        }
        return true;
    }
    s->regs[offset] = val;
    return true;
}

bool rdna4_dcn4_hdmi_train_frl(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                               rdna4_frl_rate_t requested_rate,
                               rdna4_frl_rate_t *out_achieved_rate) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS) return false;
    rdna4_frl_rate_t cur = requested_rate;
    while (cur > RDNA4_FRL_NONE) {
        if (!rdna4_dcn4_scdc_write(ctx, port, 0x31u, (uint8_t)(0x30u | (uint8_t)cur))) {
            return false;
        }
        uint8_t upd = 0u, ln01 = 0u;
        (void)rdna4_dcn4_scdc_read(ctx, port, 0x10u, &upd);
        (void)rdna4_dcn4_scdc_read(ctx, port, 0x41u, &ln01);
        if ((upd & 0x10u) != 0u && ln01 == 0x00u) {
            /* Clear FRL_start W1C */
            (void)rdna4_dcn4_scdc_write(ctx, port, 0x10u, 0x10u);
            if (out_achieved_rate) *out_achieved_rate = cur;
            return true;
        }
        /* Step down rate: 48->40->32->24->18->9 Gbps */
        cur = (rdna4_frl_rate_t)((int)cur - 1);
    }
    /* Fallback to HDMI 2.0 TMDS */
    (void)rdna4_dcn4_scdc_write(ctx, port, 0x31u, 0x00u);
    (void)rdna4_dcn4_scdc_write(ctx, port, 0x20u, 0x03u);
    if (out_achieved_rate) *out_achieved_rate = RDNA4_FRL_NONE;
    return true;
}

void rdna4_dcn4_hdmi_inject_ced(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                                uint16_t ch0, uint16_t ch1, uint16_t ch2, uint16_t ch3) {
    if (!ctx || port >= RDNA4_DCN_MAX_PORTS) return;
    rdna4_hdmi_scdc_state_t *s = &ctx->ports[port].scdc;
    s->ced_errors[0] = ch0;
    s->ced_errors[1] = ch1;
    s->ced_errors[2] = ch2;
    s->ced_errors[3] = ch3;
    scdc_update_ced_checksum(s);
}

bool rdna4_dcn4_ddc_read_edid(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                              uint8_t *out_buf, size_t cap, size_t *out_len) {
    if (!ctx || !out_buf || port >= RDNA4_DCN_MAX_PORTS) return false;
    const rdna4_dcn_port_t *pt = &ctx->ports[port];
    if (!pt->connected || pt->edid_len == 0u || cap < pt->edid_len) return false;
    memcpy(out_buf, pt->edid, pt->edid_len);
    if (out_len) *out_len = pt->edid_len;
    return true;
}

/* ---- AUX FIFO Transaction Execution (matches dp_aux_transport.h) ---- */
static void aux_execute_transaction(rdna4_dcn4_ctx_t *ctx, uint32_t inst) {
    rdna4_dcn_port_t *pt = &ctx->ports[inst];
    if (!pt->connected || pt->aux_tx_len < 3u) {
        pt->aux_sw_status = 0x00000201u; /* DONE | DISCONNECTED */
        pt->aux_sw_ctl &= ~1u;
        return;
    }

    const uint8_t b0 = pt->aux_tx_buf[0];
    const uint8_t action = b0 & 0xF0u;
    const uint32_t addr = (((uint32_t)(b0 & 0x0Fu)) << 16) |
                          ((uint32_t)pt->aux_tx_buf[1] << 8) |
                          (uint32_t)pt->aux_tx_buf[2];
    const uint32_t len = (pt->aux_tx_len >= 4u) ? ((uint32_t)pt->aux_tx_buf[3] + 1u) : 0u;

    pt->aux_rx_len = 0u;
    pt->aux_rx_pos = 0u;

    if (action == 0x90u) { /* Native DPCD Read */
        pt->aux_rx_buf[pt->aux_rx_len++] = 0x00u; /* AUX_ACK */
        for (uint32_t i = 0u; i < len && i < 16u; ++i) {
            uint8_t val = 0u;
            if (addr + i < sizeof(pt->dpcd)) {
                val = pt->dpcd[addr + i];
            }
            pt->aux_rx_buf[pt->aux_rx_len++] = val;
        }
    } else if (action == 0x80u) { /* Native DPCD Write */
        for (uint32_t i = 0u; i < len && (4u + i) < pt->aux_tx_len; ++i) {
            const uint8_t v = pt->aux_tx_buf[4u + i];
            if (addr + i < sizeof(pt->dpcd)) {
                pt->dpcd[addr + i] = v;
            }
            if (addr + i == 0x0600u) {
                pt->dpms_d3 = (v == 0x02u);
            }
            if (addr + i == 0x0100u && v != 0u) {
                pt->dp_link_rate_code = v;
            }
            if (addr + i == 0x0101u && (v & 0x1Fu) != 0u) {
                pt->dp_lane_count = v & 0x1Fu;
                pt->link_trained = true;
                pt->dpcd[0x0202] = 0x77u;
                pt->dpcd[0x0203] = 0x77u;
                pt->dpcd[0x0204] = 0x01u;
            }
        }
        pt->aux_rx_buf[pt->aux_rx_len++] = 0x00u; /* AUX_ACK */
    } else if (action == 0x00u || action == 0x40u) { /* I2C-over-AUX Write (E-DDC segment / offset) */
        if (addr == 0x30u && len >= 1u && pt->aux_tx_len >= 5u) {
            pt->i2c_edid_segment = pt->aux_tx_buf[4];
        } else if (addr == 0x50u && len >= 1u && pt->aux_tx_len >= 5u) {
            pt->i2c_edid_offset = pt->aux_tx_buf[4];
        }
        pt->aux_rx_buf[pt->aux_rx_len++] = 0x00u; /* I2C_ACK */
    } else if (action == 0x10u || action == 0x50u) { /* I2C-over-AUX Read (EDID) */
        pt->aux_rx_buf[pt->aux_rx_len++] = 0x00u; /* I2C_ACK */
        if (addr == 0x50u) {
            for (uint32_t i = 0u; i < len && i < 16u; ++i) {
                const size_t pos = (size_t)pt->i2c_edid_segment * 256u + pt->i2c_edid_offset;
                pt->aux_rx_buf[pt->aux_rx_len++] = (pos < pt->edid_len) ? pt->edid[pos] : 0u;
                pt->i2c_edid_offset = (uint16_t)((pt->i2c_edid_offset + 1u) & 0xFFu);
            }
        }
    } else {
        pt->aux_rx_buf[pt->aux_rx_len++] = 0x10u; /* AUX_NACK */
    }

    pt->aux_sw_status = 0x00000001u | ((pt->aux_rx_len & 0x1Fu) << 24); /* DONE + REPLY_SIZE */
    pt->aux_sw_ctl &= ~1u;
    (void)ctx;
}

/* ---- Hardware Invariant Checks ---- */
static bool pipe_is_powered(const rdna4_dcn4_ctx_t *ctx, uint32_t pipe) {
    return pipe < RDNA4_DCN_MAX_PIPES && ctx->pipes[pipe].domain_powered;
}

static bool trap_if_power_gated(rdna4_dcn4_ctx_t *ctx, uint32_t pipe,
                                uint32_t reg_dw, bool is_write, const char *blk) {
    if (pipe >= RDNA4_DCN_MAX_PIPES) return false;
    if (!pipe_is_powered(ctx, pipe)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Fatal bus-hang: %s %s to power-gated DOMAIN%u (reg 0x%x)",
                 blk, is_write ? "write" : "read", pipe, reg_dw);
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_POWER_GATED_MMIO, true,
                               pipe, reg_dw, is_write ? 1u : 0u, "dcn4/pg", msg);
        return true;
    }
    return false;
}

static void check_det_crb_budget(rdna4_dcn4_ctx_t *ctx, uint32_t reg_dw) {
    uint32_t total = ctx->compbuf_programmed_segs;
    for (uint32_t p = 0u; p < RDNA4_DCN_MAX_PIPES; ++p) {
        total += ctx->pipes[p].det_programmed_segs;
    }
    if (total > RDNA4_DCN_CRB_MAX_SEGMENTS) {
        ctx->compbuf_config_error = true;
        ctx->seg2[SEG2_COMPBUF_CTRL] |= 0x80000000u; /* CONFIG_ERROR [31] */
        char msg[128];
        snprintf(msg, sizeof(msg), "CRB/DET overflow: COMPBUF(%u)+DET_SUM=%u > %u segments",
                 ctx->compbuf_programmed_segs, total, RDNA4_DCN_CRB_MAX_SEGMENTS);
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_DET_BUDGET_OVERFLOW, true,
                               0u, reg_dw, total, "dcn4/det", msg);
    } else {
        ctx->compbuf_config_error = false;
        ctx->seg2[SEG2_COMPBUF_CTRL] &= ~0x80000000u;
    }
}

static void check_fams2_vrr_conflict(rdna4_dcn4_ctx_t *ctx, uint32_t pipe, uint32_t reg_dw) {
    if (!ctx->psp_smu || !rdna4_smu_fams2_is_active(ctx->psp_smu)) return;
    for (uint32_t p = 0u; p < RDNA4_DCN_MAX_PIPES; ++p) {
        if (ctx->pipes[p].otg_enabled && ctx->pipes[p].vrr_hw_active) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Simultaneous FAMS2 v2.1 + hardware VRR conflict on OTG%u", p);
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_FAMS2_VRR_CONFLICT, true,
                                   p, reg_dw, 0u, "dcn4/fams2-vrr", msg);
            return;
        }
    }
    (void)pipe;
}

static void check_fams2_topology(rdna4_dcn4_ctx_t *ctx, uint32_t reg_dw) {
    if (!ctx->psp_smu || !rdna4_smu_fams2_is_active(ctx->psp_smu)) return;
    uint32_t lit_mask = 0u;
    for (uint32_t p = 0u; p < RDNA4_DCN_MAX_PIPES; ++p) {
        if (ctx->pipes[p].otg_enabled) {
            lit_mask |= (1u << p);
        }
    }
    const uint32_t armed_mask = ctx->psp_smu->smu.fams2_stream_mask;
    if ((armed_mask & ~lit_mask) != 0u) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "FAMS2 v2.1 stream mask 0x%x includes unlit OTG (lit=0x%x)",
                 armed_mask, lit_mask);
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION, true,
                               armed_mask, reg_dw, lit_mask, "dcn4/fams2", msg);
    } else if (lit_mask != 0u && (lit_mask & ~armed_mask) != 0u) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "Active OTG(s) 0x%x omitted from armed FAMS2 v2.1 stream mask 0x%x",
                 lit_mask & ~armed_mask, armed_mask);
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION, true,
                               lit_mask, reg_dw, armed_mask, "dcn4/fams2", msg);
    }
}

static bool pipes_are_odm_partners(const rdna4_dcn4_ctx_t *ctx, uint32_t a, uint32_t b) {
    for (uint32_t o = 0u; o < RDNA4_DCN_MAX_PIPES; ++o) {
        const rdna4_dcn_pipe_t *op = &ctx->pipes[o];
        if (op->otg_enabled && op->odm_combine_mode == 1u) {
            if ((op->odm_seg_pipes[0] == a && op->odm_seg_pipes[1] == b) ||
                (op->odm_seg_pipes[0] == b && op->odm_seg_pipes[1] == a)) {
                return true;
            }
        }
    }
    return false;
}

static bool odm_owning_otg_locked(const rdna4_dcn4_ctx_t *ctx, uint32_t pipe) {
    if (pipe >= RDNA4_DCN_MAX_PIPES) return false;
    if (ctx->pipes[pipe].otg_master_locked) return true;
    for (uint32_t o = 0u; o < RDNA4_DCN_MAX_PIPES; ++o) {
        const rdna4_dcn_pipe_t *op = &ctx->pipes[o];
        if (op->odm_combine_mode == 1u && op->otg_master_locked &&
            (op->odm_seg_pipes[0] == pipe || op->odm_seg_pipes[1] == pipe)) {
            return true;
        }
    }
    return false;
}

static void dcn4_commit_pipe_ogam(rdna4_dcn4_ctx_t *ctx, uint32_t pipe) {
    if (pipe >= RDNA4_DCN_MAX_PIPES || !ctx->pipes[pipe].domain_powered) return;
    rdna4_dcn_pipe_t *pp = &ctx->pipes[pipe];
    pp->ogam_mode_cur = pp->ogam_mode_prog;
    pp->ogam_bank_cur = pp->ogam_bank_prog;
    const uint32_t ogam_off = SEG3_OGAM0_BASE + pipe * SEG3_OGAM_STRIDE + SEG3_OGAM_REL_CONTROL;
    uint32_t ogam_ctl = ctx->seg3[ogam_off];
    ogam_ctl = (ogam_ctl & ~0x00000380u) |
               ((pp->ogam_mode_cur & 3u) << 7) |
               ((pp->ogam_bank_cur & 1u) << 9);
    ctx->seg3[ogam_off] = ogam_ctl;
}

static void check_dsc_odm_mismatch(rdna4_dcn4_ctx_t *ctx) {
    for (uint32_t otg = 0u; otg < RDNA4_DCN_MAX_PIPES; ++otg) {
        const rdna4_dcn_pipe_t *op = &ctx->pipes[otg];
        if (!op->otg_enabled || op->odm_combine_mode != 1u) continue;
        const uint32_t seg_width =
            ctx->seg2[SEG2_OPTC0_WIDTH_CTRL + otg * SEG2_ODM_STRIDE] & 0x7FFFu;
        for (uint32_t s = 0u; s < 2u; ++s) {
            const uint32_t dsc_idx = op->odm_seg_pipes[s];
            if (dsc_idx >= RDNA4_DCN_MAX_PIPES) continue;
            if (!ctx->pipes[dsc_idx].dsc_domain_powered) continue;
            const uint32_t dsc_base = SEG2_DSC0_BASE + dsc_idx * SEG2_DSC_STRIDE;
            if ((ctx->seg2[dsc_base + SEG2_DSC_REL_TOP_CTRL] & 0x1u) == 0u) continue;
            const uint32_t pps2 = ctx->seg2[dsc_base + SEG2_DSC_REL_PPS_CONFIG2];
            const uint32_t pic_width = pps2 & 0xFFFFu;
            if (seg_width == 0u || pic_width != seg_width) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "2:1 ODM%u DSC%u PIC_WIDTH=%u != OPTC_SEGMENT_WIDTH=%u",
                         otg, dsc_idx, pic_width, seg_width);
                rdna4_trap_record_push(
                    ctx->traps, RDNA4_TRAP_DSC_ODM_MISMATCH, true,
                    (otg << 4) | dsc_idx,
                    RDNA4_DMU_SEG2_BASE + dsc_base + SEG2_DSC_REL_PPS_CONFIG2,
                    (pic_width << 16) | (seg_width & 0xFFFFu),
                    "dcn4/dsc-odm", msg);
            }
        }
    }
}

static void check_hdmi_frl_format_invariants(rdna4_dcn4_ctx_t *ctx) {
    const uint32_t fifo = ctx->seg3[DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0];
    const uint32_t tb_ctrl = ctx->seg3[DCN41_SEG3_HDMI_TB_ENC_CONTROL];
    const bool fifo_active =
        (fifo & (DCN41_HDMI_SE_FIFO_ENABLE_MASK | DCN41_HDMI_SE_FIFO_STREAM_ACTIVE_MASK)) != 0u;
    const bool tb_active = (tb_ctrl & DCN41_HDMI_TB_CTRL_EN_MASK) != 0u;
    if (!fifo_active || !tb_active) return;

    const uint32_t pf = ctx->seg3[DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT];
    const uint32_t hw_enc =
        (pf & DCN41_HDMI_TB_PF_PIXEL_ENC_MASK) >> DCN41_HDMI_TB_PF_PIXEL_ENC_SHIFT;
    const uint32_t dsc_mode =
        (pf & DCN41_HDMI_TB_PF_DSC_MODE_MASK) >> DCN41_HDMI_TB_PF_DSC_MODE_SHIFT;
    const bool enc_type = (fifo & DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK) != 0u;
    const bool uncomp_fmt = (fifo & DCN41_HDMI_SE_FIFO_UNCOMP_FMT_MASK) != 0u;
    const bool comp_fmt = (fifo & DCN41_HDMI_SE_FIFO_COMP_FMT_MASK) != 0u;

    /* H2: Tri-Byte pixel format & DSC mode encoding validity */
    if (hw_enc == 3u || dsc_mode == 3u ||
        (dsc_mode == 1u && hw_enc != 0u) ||
        (dsc_mode == 2u && hw_enc != 1u && hw_enc != 2u)) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "HDMI FRL TB_ENC_PIXEL_FORMAT mismatch: hw_enc=%u dsc_mode=%u",
                 hw_enc, dsc_mode);
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH, true,
                               0u, RDNA4_DMU_SEG3_BASE + DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT,
                               pf, "dcn4/hpo-fmt", msg);
    }

    /* H3: Stream encoder FIFO format agreement with TB pixel format & DSC mode */
    const bool comp_disagree = (enc_type != (dsc_mode != 0u));
    const bool comp_fmt_bad = enc_type &&
                              ((hw_enc == 0u && comp_fmt) ||
                               ((hw_enc == 1u || hw_enc == 2u) && !comp_fmt));
    const bool uncomp_fmt_bad = !enc_type &&
                                ((hw_enc == 2u && !uncomp_fmt) ||
                                 (hw_enc != 2u && uncomp_fmt));
    if (comp_disagree || comp_fmt_bad || uncomp_fmt_bad) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "HDMI FRL FIFO_CTRL0 mismatch: enc_type=%u uncomp=%u comp=%u vs hw_enc=%u dsc=%u",
                 enc_type ? 1u : 0u, uncomp_fmt ? 1u : 0u, comp_fmt ? 1u : 0u, hw_enc, dsc_mode);
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH, true,
                               0u, RDNA4_DMU_SEG3_BASE + DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
                               fifo, "dcn4/hpo-fmt", msg);
    }

    /* H4: Reserved Tri-Byte borrow mode (bits[1:0] == 3) */
    const uint32_t tb_mode = ctx->seg3[DCN41_SEG3_HDMI_TB_ENC_MODE];
    if ((tb_mode & DCN41_HDMI_TB_MODE_BORROW_MASK) == 3u) {
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH, true,
                               0u, RDNA4_DMU_SEG3_BASE + DCN41_SEG3_HDMI_TB_ENC_MODE,
                               tb_mode, "dcn4/hpo-fmt",
                               "HDMI FRL TB_ENC_MODE uses reserved borrow mode 3");
    }

    /* H5: OTG_V_SYNC_MODE (bit 8) must match compressed (1) vs uncompressed (0) FRL */
    const uint32_t otg =
        ctx->seg3[DCN41_SEG3_HDMI_STREAM_ENC_INPUT_MUX_CTRL] & DCN41_HDMI_SE_INPUT_MUX_SRC_MASK;
    if (otg < RDNA4_DCN_MAX_PIPES) {
        const uint32_t vsync_off = SEG2_OTG0_VSYNC_A_CNTL + otg * SEG2_OTG_STRIDE;
        const uint32_t vsync_val = ctx->seg2[vsync_off];
        const bool vsync_mode = (vsync_val & 0x00000100u) != 0u;
        if (vsync_mode != enc_type) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "HDMI FRL OTG%u_V_SYNC_MODE=%u mismatches compressed=%u",
                     otg, vsync_mode ? 1u : 0u, enc_type ? 1u : 0u);
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH, true,
                                   otg, RDNA4_DMU_SEG2_BASE + vsync_off,
                                   vsync_val, "dcn4/hpo-fmt", msg);
        }
    }

    /* H6: DSC CVTEM VPG4 slots 4..9 must have line > 0 and EMP=0 */
    if (dsc_mode != 0u) {
        for (uint32_t slot = 4u; slot <= 9u; ++slot) {
            const uint32_t ctrl_reg = (slot < 8u)
                ? ctx->seg3[DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0]
                : ctx->seg3[DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1];
            const uint32_t nibble_shift = (slot & 7u) * 4u;
            const bool send_en = ((ctrl_reg >> nibble_shift) & 0x1u) != 0u;
            if (!send_en) continue;
            const uint32_t line_off = DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + (slot / 2u);
            const uint32_t line_reg = ctx->seg3[line_off];
            const uint32_t half = (line_reg >> ((slot & 1u) * 16u)) & 0xFFFFu;
            const uint32_t line_num = half & 0x7FFFu;
            const bool is_emp = (half & 0x8000u) != 0u;
            if (line_num == 0u || is_emp) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "HDMI FRL DSC CVTEM slot %u invalid: line=%u emp=%u (need line>0, emp=0)",
                         slot, line_num, is_emp ? 1u : 0u);
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HDMI_FRL_FORMAT_MISMATCH, true,
                                       slot, RDNA4_DMU_SEG3_BASE + line_off,
                                       half, "dcn4/hpo-fmt", msg);
            }
        }
    }
}

static void check_odm_ogam_asymmetry(rdna4_dcn4_ctx_t *ctx) {
    for (uint32_t otg = 0u; otg < RDNA4_DCN_MAX_PIPES; ++otg) {
        const rdna4_dcn_pipe_t *op = &ctx->pipes[otg];
        if (!op->otg_enabled || op->odm_combine_mode != 1u || op->otg_master_locked) continue;
        const uint32_t p0 = op->odm_seg_pipes[0];
        const uint32_t p1 = op->odm_seg_pipes[1];
        if (p0 >= RDNA4_DCN_MAX_PIPES || p1 >= RDNA4_DCN_MAX_PIPES || p0 == p1) continue;
        const rdna4_dcn_pipe_t *a = &ctx->pipes[p0];
        const rdna4_dcn_pipe_t *b = &ctx->pipes[p1];
        if (!a->domain_powered || !b->domain_powered || a->hubp_blanked || b->hubp_blanked) {
            continue;
        }
        const bool mode_diff = (a->ogam_mode_cur != b->ogam_mode_cur);
        const bool bank_diff = (a->ogam_mode_cur == 2u) && (a->ogam_bank_cur != b->ogam_bank_cur);
        if (mode_diff || bank_diff) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "2:1 ODM%u OGAM asymmetry: pipe%u(mode=%u,bank=%u) vs pipe%u(mode=%u,bank=%u)",
                     otg, p0, a->ogam_mode_cur, a->ogam_bank_cur,
                     p1, b->ogam_mode_cur, b->ogam_bank_cur);
            rdna4_trap_record_push(
                ctx->traps, RDNA4_TRAP_ODM_OGAM_ASYMMETRY, true,
                (p0 << 4) | p1,
                RDNA4_DMU_SEG3_BASE + SEG3_OGAM0_BASE + p1 * SEG3_OGAM_STRIDE,
                (a->ogam_mode_cur << 8) | (a->ogam_bank_cur << 4) |
                    (b->ogam_mode_cur << 1) | (b->ogam_bank_cur & 1u),
                "dcn4/odm-ogam", msg);
        }
    }
}

static uint32_t mcache_id_bitmask(uint32_t cfg) {
    uint32_t mask = 0u;
    const uint32_t id0 = cfg & 0xFu;
    const uint32_t id1 = (cfg >> 4) & 0xFu;
    if (id0 < 15u) mask |= (1u << id0);
    if (id1 < 15u) mask |= (1u << id1);
    return mask;
}

static void check_mcache_collision(rdna4_dcn4_ctx_t *ctx) {
    for (uint32_t a = 0u; a < RDNA4_DCN_MAX_PIPES; ++a) {
        const rdna4_dcn_pipe_t *pa = &ctx->pipes[a];
        if (!pa->domain_powered || pa->hubp_blanked || !pa->dcc_enabled ||
            pa->mcache_id_config == 0xFFFFFFFFu) {
            continue;
        }
        const uint32_t mask_a = mcache_id_bitmask(pa->mcache_id_config);
        if (mask_a == 0u) continue;
        for (uint32_t b = a + 1u; b < RDNA4_DCN_MAX_PIPES; ++b) {
            const rdna4_dcn_pipe_t *pb = &ctx->pipes[b];
            if (!pb->domain_powered || pb->hubp_blanked || !pb->dcc_enabled ||
                pb->mcache_id_config == 0xFFFFFFFFu) {
                continue;
            }
            if (pipes_are_odm_partners(ctx, a, b)) {
                continue; /* 2:1 ODM sibling pipes legitimately share head MCACHE IDs */
            }
            const uint32_t mask_b = mcache_id_bitmask(pb->mcache_id_config);
            if ((mask_a & mask_b) != 0u) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "MCACHE ID collision between HUBP%u (0x%x) and HUBP%u (0x%x)",
                         a, pa->mcache_id_config, b, pb->mcache_id_config);
                rdna4_trap_record_push(
                    ctx->traps, RDNA4_TRAP_MCACHE_COLLISION, true,
                    (a << 4) | b,
                    RDNA4_DMU_SEG2_BASE + SEG2_HUBP0_MCACHEID_CFG + b * SEG2_HUBP_STRIDE,
                    mask_a & mask_b, "dcn4/mcache", msg);
            }
        }
    }
}

static void check_hpo_frl_budget(rdna4_dcn4_ctx_t *ctx) {
    uint32_t phy_frl_count = 0u;
    uint32_t mux_frl_count = 0u;
    for (uint32_t pt = 0u; pt < RDNA4_DCN_MAX_PORTS; ++pt) {
        if (ctx->ports[pt].phy_frl_enabled) phy_frl_count++;
        const uint32_t mux_val =
            ctx->seg2[DCN41_SEG2_PHY_MUX0_CONTROL + pt * DCN41_SEG2_PHY_MUX_STRIDE];
        if ((mux_val & DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL) {
            mux_frl_count++;
        }
    }
    if (phy_frl_count > 1u || mux_frl_count > 1u) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "HPO HDMI FRL budget exceeded: phy_frl_ports=%u phy_mux_frl_ports=%u (max 1)",
                 phy_frl_count, mux_frl_count);
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_FRL_BUDGET, true,
                               0u, RDNA4_DMU_SEG2_BASE + DCN41_SEG2_PHY_MUX0_CONTROL,
                               (phy_frl_count << 8) | mux_frl_count,
                               "dcn4/hpo-budget", msg);
    }
}

static void check_cross_head_hubp_aliasing(rdna4_dcn4_ctx_t *ctx) {
    for (uint32_t a = 0u; a < RDNA4_DCN_MAX_PIPES; ++a) {
        const rdna4_dcn_pipe_t *pa = &ctx->pipes[a];
        if (!pa->domain_powered || !pa->otg_enabled || pa->hubp_blanked || pa->surface_addr == 0u) {
            continue;
        }
        for (uint32_t b = a + 1u; b < RDNA4_DCN_MAX_PIPES; ++b) {
            const rdna4_dcn_pipe_t *pb = &ctx->pipes[b];
            if (!pb->domain_powered || !pb->otg_enabled || pb->hubp_blanked || pb->surface_addr == 0u) {
                continue;
            }
            if (pipes_are_odm_partners(ctx, a, b)) {
                continue; /* 2:1 ODM legitimately shares one surface across partner pipes */
            }
            /* Cross-head aliasing: two independent active heads scanning identical or overlapping
             * surface address with different pitch or colliding base address */
            const uint64_t a_bytes = (uint64_t)(pa->surface_pitch_px ? pa->surface_pitch_px : 1920u) * 4u * 1080u;
            const uint64_t b_bytes = (uint64_t)(pb->surface_pitch_px ? pb->surface_pitch_px : 1920u) * 4u * 1080u;
            const bool overlap = (pa->surface_addr < pb->surface_addr + b_bytes) &&
                                 (pb->surface_addr < pa->surface_addr + a_bytes);
            if (overlap) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "Cross-head HUBP%u/HUBP%u surface aliasing at 0x%llx / 0x%llx (pitch %u vs %u)",
                         a, b, (unsigned long long)pa->surface_addr,
                         (unsigned long long)pb->surface_addr,
                         pa->surface_pitch_px, pb->surface_pitch_px);
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HUBP_ALIASING, true,
                                       (a << 4) | b, pa->surface_addr, pa->surface_pitch_px,
                                       "dcn4/hubp", msg);
            }
        }
    }
}

static bool dcn4_commit_hubp_surface(rdna4_dcn4_ctx_t *ctx, uint32_t pipe, bool count_flip) {
    rdna4_dcn_pipe_t *p = &ctx->pipes[pipe];
    if (p->surface_addr == 0u) return false;

    if (p->surface_vmid != 0u && ctx->gmc != NULL) {
        rdna4_vm_walk_result_t wr;
        memset(&wr, 0, sizeof(wr));
        if (!rdna4_gmc_vm_walk(ctx->gmc, p->surface_vmid, p->surface_addr,
                               false /* display read-only */, "dcn4/hubp", &wr) || !wr.ok) {
            p->last_vm_walk_ok = false;
            p->last_vm_dcc = false;
            p->last_vm_phys_addr = 0u;
            p->vm_fault_count++;
            p->hubp_underflow_sticky |= 0x10000000u;
            ctx->seg2[SEG2_HUBP0_CNTL + pipe * SEG2_HUBP_STRIDE] |= 0x10000000u;
            return false;
        }
        p->last_vm_walk_ok = true;
        p->last_vm_dcc = wr.dcc_enabled;
        p->last_vm_phys_addr = wr.phys_addr;
        p->active_vmid = p->surface_vmid;
    } else {
        if (p->dcc_enabled) {
            /* GFX12 Inline DCC requires GPUVM PTE.DCC=1; VMID 0 physical scanout cannot carry DCC. */
            p->last_vm_walk_ok = false;
            p->last_vm_dcc = false;
            p->hubp_underflow_sticky |= 0x10000000u;
            ctx->seg2[SEG2_HUBP0_CNTL + pipe * SEG2_HUBP_STRIDE] |= 0x10000000u;
            return false;
        }
        p->active_vmid = 0u;
        p->last_vm_walk_ok = true;
        p->last_vm_dcc = false;
        p->last_vm_phys_addr = p->surface_addr;
    }

    p->earliest_inuse_addr = p->surface_addr;
    ctx->seg2[SEG2_HUBP0_EARLIEST_LO + pipe * SEG2_HUBP_STRIDE] = (uint32_t)(p->surface_addr & 0xFFFFFFFFu);
    ctx->seg2[SEG2_HUBP0_EARLIEST_HI + pipe * SEG2_HUBP_STRIDE] = (uint32_t)(p->surface_addr >> 32);
    ctx->seg2[SEG2_HUBP0_FLIP_CTRL + pipe * SEG2_HUBP_STRIDE] &= ~(1u << 8); /* Clear FLIP_PENDING */
    if (count_flip) {
        p->flip_count++;
    }
    return true;
}

void rdna4_dcn4_tick_frame(rdna4_dcn4_ctx_t *ctx) {
    if (!ctx) return;
    for (uint32_t p = 0u; p < RDNA4_DCN_MAX_PIPES; ++p) {
        rdna4_dcn_pipe_t *pipe = &ctx->pipes[p];
        if (!pipe->otg_enabled) continue;

        pipe->otg_frame_count++;
        ctx->seg2[SEG2_OTG0_FRAME_CNT + p * SEG2_OTG_STRIDE] = pipe->otg_frame_count;

        /* Lock leak detector: OTG_MASTER_UPDATE_LOCK or SURFACE_UPDATE_LOCK held across frame */
        if (pipe->otg_master_locked) {
            pipe->otg_lock_held_frames++;
            if (pipe->otg_lock_held_frames >= 2u) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Leaked OTG%u_MASTER_UPDATE_LOCK held for %u frames",
                         p, pipe->otg_lock_held_frames);
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_LOCK_LEAK, true,
                                       p, RDNA4_DMU_SEG2_BASE + SEG2_OTG0_MASTER_LOCK + p * SEG2_OTG_STRIDE,
                                       pipe->otg_lock_held_frames, "dcn4/lock", msg);
            }
        }
        if (pipe->surface_update_locked) {
            pipe->surface_lock_held_frames++;
            if (pipe->surface_lock_held_frames >= 2u) {
                char msg[128];
                snprintf(msg, sizeof(msg), "Leaked HUBP%u SURFACE_UPDATE_LOCK held for %u frames",
                         p, pipe->surface_lock_held_frames);
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_LOCK_LEAK, true,
                                       p, RDNA4_DMU_SEG2_BASE + SEG2_HUBP0_FLIP_CTRL + p * SEG2_HUBP_STRIDE,
                                       pipe->surface_lock_held_frames, "dcn4/lock", msg);
            }
        }

        /* Commit double-buffered surface address & OGAM bank on unlocked VUPDATE */
        if (!pipe->otg_master_locked && !pipe->surface_update_locked && pipe->domain_powered) {
            if (pipe->surface_addr != 0u &&
                (pipe->earliest_inuse_addr != pipe->surface_addr ||
                 pipe->active_vmid != pipe->surface_vmid ||
                 (pipe->surface_vmid != 0u && !pipe->last_vm_walk_ok))) {
                (void)dcn4_commit_hubp_surface(ctx, p, true);
            }
            dcn4_commit_pipe_ogam(ctx, p);
        }
        /* Also commit 2:1 ODM partner pipe on the owning OTG's unlocked VUPDATE */
        if (!pipe->otg_master_locked && pipe->odm_combine_mode == 1u) {
            for (uint32_t s = 0u; s < 2u; ++s) {
                const uint32_t sp = pipe->odm_seg_pipes[s];
                if (sp >= RDNA4_DCN_MAX_PIPES || sp == p) continue;
                rdna4_dcn_pipe_t *partner = &ctx->pipes[sp];
                if (!partner->surface_update_locked && partner->domain_powered) {
                    if (partner->surface_addr != 0u &&
                        (partner->earliest_inuse_addr != partner->surface_addr ||
                         partner->active_vmid != partner->surface_vmid ||
                         (partner->surface_vmid != 0u && !partner->last_vm_walk_ok))) {
                        (void)dcn4_commit_hubp_surface(ctx, sp, true);
                    }
                    dcn4_commit_pipe_ogam(ctx, sp);
                }
            }
        }

        if (ctx->host_ops.raise_irq) {
            ctx->host_ops.raise_irq(ctx->host_ops.ctx, 0u, p, RDNA4_IRQ_SRC_VBLANK_BASE + p);
        }
    }

    check_cross_head_hubp_aliasing(ctx);
    check_fams2_vrr_conflict(ctx, 0u, 0u);
    check_fams2_topology(ctx, 0u);
    check_dsc_odm_mismatch(ctx);
    check_hdmi_frl_format_invariants(ctx);
    check_odm_ogam_asymmetry(ctx);
    check_mcache_collision(ctx);
    check_hpo_frl_budget(ctx);
}

bool rdna4_dcn4_check_invariants(rdna4_dcn4_ctx_t *ctx) {
    if (!ctx) return false;
    const uint32_t before = ctx->traps ? ctx->traps->total_recorded : 0u;
    check_det_crb_budget(ctx, RDNA4_DMU_SEG2_BASE + SEG2_COMPBUF_CTRL);
    check_cross_head_hubp_aliasing(ctx);
    check_fams2_vrr_conflict(ctx, 0u, 0u);
    check_fams2_topology(ctx, 0u);
    check_dsc_odm_mismatch(ctx);
    check_hdmi_frl_format_invariants(ctx);
    check_odm_ogam_asymmetry(ctx);
    check_mcache_collision(ctx);
    check_hpo_frl_budget(ctx);
    const uint32_t after = ctx->traps ? ctx->traps->total_recorded : 0u;
    return after == before;
}

/* ---- Segment 1/2/3 Register Accessors ---- */
static bool decode_pipe_block(uint32_t off, uint32_t base, uint32_t stride,
                              uint32_t *out_pipe, uint32_t *out_rel) {
    if (off < base || off >= base + RDNA4_DCN_MAX_PIPES * stride) return false;
    *out_pipe = (off - base) / stride;
    *out_rel  = (off - base) % stride;
    return true;
}

uint32_t rdna4_dcn4_read_seg(rdna4_dcn4_ctx_t *ctx, uint32_t seg_idx, uint32_t off) {
    if (!ctx) return 0xFFFFFFFFu;

    if (seg_idx == 1u) {
        if (off >= RDNA4_DMU_SEG1_DWORDS) return 0xFFFFFFFFu;
        return ctx->seg1[off];
    }

    if (seg_idx == 2u) {
        if (off >= RDNA4_DMU_SEG2_DWORDS) return 0xFFFFFFFFu;
        const uint32_t abs_dw = RDNA4_DMU_SEG2_BASE + off;

        /* 1. Hard-deny read/write hazard ODM_MEM_PWR_CTRL2 (0x52ef) */
        if (off == RDNA4_DCN_SEG2_HAZARD_OFF) {
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HAZARD_REG, true,
                                   0u, abs_dw, 0u, "dcn4/hazard",
                                   "Forbidden read of ODM_MEM_PWR_CTRL2 (0x52ef)");
            return 0xFFFFFFFFu;
        }

        /* 2. Power-gated HUBP0..3 read trap */
        uint32_t pipe = 0u, rel = 0u;
        if (decode_pipe_block(off, SEG2_HUBP0_BASE, SEG2_HUBP_STRIDE, &pipe, &rel)) {
            if (trap_if_power_gated(ctx, pipe, abs_dw, false, "HUBP")) {
                return 0xFFFFFFFFu;
            }
            if (off == SEG2_HUBP0_CLK_CNTL + pipe * SEG2_HUBP_STRIDE) {
                uint32_t v = ctx->seg2[off];
                if ((v & 0x00011111u) != 0u) v |= 0x00A00000u; /* CLK_STATUS */
                return v;
            }
            return ctx->seg2[off];
        }

        /* 3. Power-gated DPP/CNVC/DSCL/CM read trap */
        if (decode_pipe_block(off, SEG2_DPP0_BASE, SEG2_DPP_STRIDE, &pipe, &rel)) {
            if (trap_if_power_gated(ctx, pipe, abs_dw, false, "DPP/CNVC")) {
                return 0xFFFFFFFFu;
            }
            return ctx->seg2[off];
        }

        /* 4. Power-gated DSC0..3 read trap (DOMAIN16..19) */
        if (decode_pipe_block(off, SEG2_DSC0_BASE, SEG2_DSC_STRIDE, &pipe, &rel)) {
            if (!ctx->pipes[pipe].dsc_domain_powered) {
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_POWER_GATED_MMIO, true,
                                       16u + pipe, abs_dw, 0u, "dcn4/dsc-pg",
                                       "Fatal bus-hang: read to power-gated DSC domain");
                return 0xFFFFFFFFu;
            }
            return ctx->seg2[off];
        }

        /* 5. AUX0..3 FIFO engine reads */
        if (decode_pipe_block(off, SEG2_AUX0_BASE, SEG2_AUX_STRIDE, &pipe, &rel) && rel <= 6u) {
            rdna4_dcn_port_t *pt = &ctx->ports[pipe];
            switch (rel) {
                case 0u: return pt->aux_ctl;
                case 1u: return pt->aux_sw_ctl;
                case 2u: return pt->aux_arb_ctl;
                case 3u: return pt->aux_int_ctl;
                case 4u: return pt->aux_sw_status;
                case 6u: {
                    uint8_t byte = 0u;
                    if (pt->aux_rx_pos < pt->aux_rx_len) {
                        byte = pt->aux_rx_buf[pt->aux_rx_pos++];
                    }
                    return ((uint32_t)byte) << 8;
                }
                default: return 0u;
            }
        }

        /* 6. HPD0..3 status/control */
        if (decode_pipe_block(off, SEG2_HPD0_STATUS, SEG2_HPD_STRIDE, &pipe, &rel)) {
            if (rel == 0u) return ctx->ports[pipe].hpd_int_status;
            if (rel == 1u) return ctx->ports[pipe].hpd_int_control;
        }

        return ctx->seg2[off];
    }

    if (seg_idx == 3u) {
        if (off >= RDNA4_DMU_SEG3_DWORDS) return 0xFFFFFFFFu;
        const uint32_t abs_dw = RDNA4_DMU_SEG3_BASE + off;
        uint32_t pipe = 0u, rel = 0u;
        if (decode_pipe_block(off, SEG3_MPCC0_BASE, SEG3_MPCC_STRIDE, &pipe, &rel)) {
            if (trap_if_power_gated(ctx, pipe, abs_dw, false, "MPCC")) {
                return 0xFFFFFFFFu;
            }
            return ctx->seg3[off];
        }
        if (decode_pipe_block(off, SEG3_OGAM0_BASE, SEG3_OGAM_STRIDE, &pipe, &rel)) {
            if (trap_if_power_gated(ctx, pipe, abs_dw, false, "MPCC_OGAM")) {
                return 0xFFFFFFFFu;
            }
            return ctx->seg3[off];
        }
        if (is_seg3_hpo_hdmi_block(off)) {
            if ((ctx->seg3[DCN41_SEG3_HPO_TOP_CLOCK_CONTROL] & HPO_TOP_SOCCLK_UNMASK) !=
                HPO_TOP_SOCCLK_UNMASK) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "Fatal bus-hang: HPO HDMI Seg3 read (0x%x) while HPO_SOCCLK is gated",
                         off);
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                       0u, abs_dw, ctx->seg3[DCN41_SEG3_HPO_TOP_CLOCK_CONTROL],
                                       "dcn4/hpo-clk", msg);
                return 0xFFFFFFFFu;
            }
            return ctx->seg3[off];
        }
        return ctx->seg3[off];
    }

    return 0xFFFFFFFFu;
}

bool rdna4_dcn4_write_seg(rdna4_dcn4_ctx_t *ctx, uint32_t seg_idx, uint32_t off, uint32_t val) {
    if (!ctx) return false;

    if (seg_idx == 1u) {
        if (off >= RDNA4_DMU_SEG1_DWORDS) return false;
        if (off == DCN41_SEG1_DTBCLK_P_CNTL) {
            for (uint32_t otg = 0u; otg < DCN41_HPO_HDMI_MAX_OTGS; ++otg) {
                const bool en = (val & DCN41_DTBCLK_P_EN_MASK(otg)) != 0u;
                const uint32_t src =
                    (val & DCN41_DTBCLK_P_SRC_MASK(otg)) >> DCN41_DTBCLK_P_SRC_SHIFT(otg);
                if (en && src == DCN41_DTBCLK_P_SRC_DTBCLK0) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "Fatal DTBCLK_P%u enabled on unclocked DTBCLK0 (src=2); use DPREFCLK",
                             otg);
                    rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_DTBCLK_UNCLOCKED, true,
                                           otg, RDNA4_DMU_SEG1_BASE + off, val,
                                           "dcn4/hpo-clk", msg);
                    return false;
                }
            }
        }
        ctx->seg1[off] = val;
        return true;
    }

    if (seg_idx == 2u) {
        if (off >= RDNA4_DMU_SEG2_DWORDS) return false;
        const uint32_t abs_dw = RDNA4_DMU_SEG2_BASE + off;

        /* 1. Hard-deny hazard register ODM_MEM_PWR_CTRL2 */
        if (off == RDNA4_DCN_SEG2_HAZARD_OFF) {
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HAZARD_REG, true,
                                   0u, abs_dw, val, "dcn4/hazard",
                                   "Forbidden write to ODM_MEM_PWR_CTRL2 (0x52ef)");
            return false;
        }

        /* 1b. HPO HDMI FRL char/PHY symbol clock mux ordering traps */
        if (off == DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL) {
            if ((val & DCN41_HDMICHARCLK0_EN_MASK) != 0u) {
                const uint32_t phy =
                    (val & DCN41_HDMICHARCLK0_SRC_SEL_MASK) >> DCN41_HDMICHARCLK0_SRC_SEL_SHIFT;
                if (phy >= RDNA4_DCN_MAX_PORTS || !ctx->ports[phy].phy_frl_enabled) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "Fatal clock-order: HDMICHARCLK0_EN=1 before PHY%u FRL enable",
                             phy);
                    rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                           phy, abs_dw, val, "dcn4/hpo-clk", msg);
                    return false;
                }
            } else {
                ctx->seg3[DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL] &= ~DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK;
            }
            ctx->seg2[off] = val;
            return true;
        }
        if (off >= DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL &&
            off < DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + RDNA4_DCN_MAX_PORTS) {
            const uint32_t phy = off - DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL;
            const uint32_t src =
                (val & DCN41_PHYSYMCLK_SRC_SEL_MASK) >> DCN41_PHYSYMCLK_SRC_SEL_SHIFT;
            if (src == DCN41_PHYSYMCLK_SRC_PHYD18CLK && !ctx->ports[phy].phy_frl_enabled) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "Fatal clock-order: PHY%uSYMCLK muxed to PHYD18CLK before PHY FRL enable",
                         phy);
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                       phy, abs_dw, val, "dcn4/hpo-clk", msg);
                return false;
            }
            ctx->seg2[off] = val;
            return true;
        }
        if (off >= DCN41_SEG2_PHY_MUX0_CONTROL &&
            off < DCN41_SEG2_PHY_MUX0_CONTROL + RDNA4_DCN_MAX_PORTS * DCN41_SEG2_PHY_MUX_STRIDE &&
            ((off - DCN41_SEG2_PHY_MUX0_CONTROL) % DCN41_SEG2_PHY_MUX_STRIDE) == 0u) {
            const uint32_t phy = (off - DCN41_SEG2_PHY_MUX0_CONTROL) / DCN41_SEG2_PHY_MUX_STRIDE;
            if ((val & DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL) {
                for (uint32_t other = 0u; other < RDNA4_DCN_MAX_PORTS; ++other) {
                    if (other == phy) continue;
                    const uint32_t other_val =
                        ctx->seg2[DCN41_SEG2_PHY_MUX0_CONTROL + other * DCN41_SEG2_PHY_MUX_STRIDE];
                    if ((other_val & DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "HPO HDMI FRL budget exceeded: PHY_MUX%u routed to HDMI_FRL while PHY_MUX%u holds it",
                                 phy, other);
                        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_FRL_BUDGET, true,
                                               (phy << 4) | other, abs_dw, val,
                                               "dcn4/hpo-budget", msg);
                        return false;
                    }
                }
                if (!ctx->ports[phy].phy_frl_enabled) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "Fatal clock-order: PHY_MUX%u routed to HDMI_FRL before PHY FRL enable",
                             phy);
                    rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                           phy, abs_dw, val, "dcn4/hpo-clk", msg);
                    return false;
                }
            }
            ctx->seg2[off] = val;
            return true;
        }

        /* 2. DOMAIN0..3_PG_CONFIG power gating control */
        uint32_t pipe = 0u, rel = 0u;
        if (decode_pipe_block(off, SEG2_DOMAIN0_PG_CFG, SEG2_DOMAIN_STRIDE, &pipe, &rel) && rel == 0u) {
            ctx->seg2[off] = val;
            const bool force_on = (val & 0x00000001u) != 0u;
            const bool gate_req = (val & 0x00000100u) != 0u;
            if (force_on && !gate_req) {
                ctx->pipes[pipe].domain_powered = true;
                ctx->seg2[SEG2_DOMAIN0_PG_STAT + pipe * SEG2_DOMAIN_STRIDE] = 0x00000000u;
            } else if (gate_req && !force_on) {
                ctx->pipes[pipe].domain_powered = false;
                ctx->seg2[SEG2_DOMAIN0_PG_STAT + pipe * SEG2_DOMAIN_STRIDE] = 0x80000000u;
            }
            return true;
        }

        /* 2b. DOMAIN16..19_PG_CONFIG (DSC0..3) */
        if (decode_pipe_block(off, SEG2_DOMAIN16_PG_CFG, SEG2_DOMAIN_STRIDE, &pipe, &rel) && rel == 0u) {
            ctx->seg2[off] = val;
            const bool force_on = (val & 0x00000001u) != 0u;
            const bool gate_req = (val & 0x00000100u) != 0u;
            if (force_on && !gate_req) {
                ctx->pipes[pipe].dsc_domain_powered = true;
                ctx->seg2[SEG2_DOMAIN16_PG_STAT + pipe * SEG2_DOMAIN_STRIDE] = 0x00000000u;
            } else if (gate_req && !force_on) {
                ctx->pipes[pipe].dsc_domain_powered = false;
                ctx->seg2[SEG2_DOMAIN16_PG_STAT + pipe * SEG2_DOMAIN_STRIDE] = 0x80000000u;
            }
            return true;
        }

        /* 3. DMUB INBOX0 HW lock: bit 23 = lock, bit 24 = should_release.
         * Real DMUB sets SCRATCH17 != 0 as completion ACK for BOTH lock and unlock.
         */
        if (off == SEG2_DMUB_INBOX0_WPTR) {
            ctx->seg2[off] = val;
            const bool lock_or_unlock = (val & ((1u << 23) | (1u << 24))) != 0u;
            ctx->seg2[SEG2_DMUB_SCRATCH17] = lock_or_unlock ? 1u : 0u;
            return true;
        }

        /* 4. COMPBUF_CTRL & DET0..3_CTRL CRB budget enforcement */
        if (off == SEG2_COMPBUF_CTRL) {
            const uint32_t req = val & 0x1Fu;
            ctx->compbuf_programmed_segs = req;
            check_det_crb_budget(ctx, abs_dw);
            if (!ctx->compbuf_config_error) {
                ctx->compbuf_current_segs = req;
                ctx->seg2[off] = (val & ~0x00001F00u) | (req << 8);
            } else {
                ctx->seg2[off] = (val & ~0x00001F00u) | (ctx->compbuf_current_segs << 8) | 0x80000000u;
            }
            return true;
        }
        if (off >= SEG2_DET0_CTRL && off < SEG2_DET0_CTRL + RDNA4_DCN_MAX_PIPES) {
            const uint32_t p = off - SEG2_DET0_CTRL;
            const uint32_t req = val & 0x1Fu;
            ctx->pipes[p].det_programmed_segs = req;
            check_det_crb_budget(ctx, abs_dw);
            if (!ctx->compbuf_config_error) {
                ctx->pipes[p].det_current_segs = req;
                ctx->seg2[off] = (val & ~0x00001F00u) | (req << 8);
            } else {
                ctx->seg2[off] = (val & ~0x00001F00u) | (ctx->pipes[p].det_current_segs << 8);
            }
            return true;
        }

        /* 5. Power-gated HUBP0..3 writes */
        if (decode_pipe_block(off, SEG2_HUBP0_BASE, SEG2_HUBP_STRIDE, &pipe, &rel)) {
            if (trap_if_power_gated(ctx, pipe, abs_dw, true, "HUBP")) {
                return false;
            }
            rdna4_dcn_pipe_t *p = &ctx->pipes[pipe];
            ctx->seg2[off] = val;

            if (off == SEG2_HUBP0_TILING_CFG + pipe * SEG2_HUBP_STRIDE) {
                p->tiling_sw_mode = val & 0x7u;
            } else if (off == SEG2_HUBP0_MCACHE_SPLIT + pipe * SEG2_HUBP_STRIDE) {
                p->mcache_split_coord = val;
            } else if (off == SEG2_HUBP0_MCACHEID_CFG + pipe * SEG2_HUBP_STRIDE) {
                p->mcache_id_config = val;
            } else if (off == SEG2_HUBP0_CNTL + pipe * SEG2_HUBP_STRIDE) {
                p->hubp_blanked = (val & 0x00000001u) != 0u;
                if ((val & 0x80000000u) != 0u) { /* HUBP_UNDERFLOW_CLEAR */
                    p->hubp_underflow_sticky = 0u;
                }
                uint32_t out = (val & ~0xF000000Au) | (p->hubp_underflow_sticky & 0x70000000u);
                if (p->hubp_blanked) {
                    out |= 0x0000000Au; /* NO_OUTSTANDING_REQ[1] | IN_BLANK[3] */
                }
                ctx->seg2[off] = out;
            } else if (off == SEG2_HUBP0_SURF_PITCH + pipe * SEG2_HUBP_STRIDE) {
                p->surface_pitch_px = (val & 0x3FFFu) + 1u;
            } else if (off == SEG2_HUBP0_VMID_SET0 + pipe * SEG2_HUBP_STRIDE) {
                p->surface_vmid = val & 0xFu;
            } else if (off == SEG2_HUBP0_SURF_CTRL + pipe * SEG2_HUBP_STRIDE) {
                p->dcc_enabled = (val & 0x2u) != 0u;
            } else if (off == SEG2_HUBP0_PRI_ADDR_LO + pipe * SEG2_HUBP_STRIDE) {
                p->surface_addr = (p->surface_addr & 0xFFFFFFFF00000000ULL) | val;
                if (!odm_owning_otg_locked(ctx, pipe) && !p->surface_update_locked) {
                    if (p->surface_vmid == 0u) {
                        p->active_vmid = 0u;
                        p->last_vm_walk_ok = true;
                        p->last_vm_dcc = false;
                        p->last_vm_phys_addr = p->surface_addr;
                        p->earliest_inuse_addr = p->surface_addr;
                        ctx->seg2[SEG2_HUBP0_EARLIEST_LO + pipe * SEG2_HUBP_STRIDE] = val;
                    } else {
                        ctx->seg2[SEG2_HUBP0_FLIP_CTRL + pipe * SEG2_HUBP_STRIDE] |= (1u << 8);
                    }
                }
            } else if (off == SEG2_HUBP0_PRI_ADDR_HI + pipe * SEG2_HUBP_STRIDE) {
                p->surface_addr = (p->surface_addr & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
                if (!odm_owning_otg_locked(ctx, pipe) && !p->surface_update_locked) {
                    if (p->surface_vmid == 0u) {
                        p->active_vmid = 0u;
                        p->last_vm_walk_ok = true;
                        p->last_vm_dcc = false;
                        p->last_vm_phys_addr = p->surface_addr;
                        p->earliest_inuse_addr = p->surface_addr;
                        ctx->seg2[SEG2_HUBP0_EARLIEST_HI + pipe * SEG2_HUBP_STRIDE] = val;
                        p->flip_count++;
                    } else {
                        ctx->seg2[SEG2_HUBP0_FLIP_CTRL + pipe * SEG2_HUBP_STRIDE] |= (1u << 8);
                    }
                }
            } else if (off == SEG2_HUBP0_FLIP_CTRL + pipe * SEG2_HUBP_STRIDE) {
                /* Bit 0: SURFACE_UPDATE_LOCK (in flip control context) */
                p->surface_update_locked = (val & 0x00000001u) != 0u;
                if (!p->surface_update_locked) {
                    p->surface_lock_held_frames = 0u;
                    if (!odm_owning_otg_locked(ctx, pipe) && p->surface_addr != 0u) {
                        (void)dcn4_commit_hubp_surface(ctx, pipe, false);
                    }
                }
            }
            return true;
        }

        /* 6. Power-gated DPP/CNVC/DSCL/CM writes */
        if (decode_pipe_block(off, SEG2_DPP0_BASE, SEG2_DPP_STRIDE, &pipe, &rel)) {
            if (trap_if_power_gated(ctx, pipe, abs_dw, true, "DPP/CNVC")) {
                return false;
            }
            ctx->seg2[off] = val;
            if (off == SEG2_CNVC0_PIX_FMT + pipe * SEG2_DPP_STRIDE) {
                ctx->pipes[pipe].pixel_format = val & 0x7Fu;
            }
            return true;
        }

        /* 7. Power-gated DSC0..3 writes */
        if (decode_pipe_block(off, SEG2_DSC0_BASE, SEG2_DSC_STRIDE, &pipe, &rel)) {
            if (!ctx->pipes[pipe].dsc_domain_powered) {
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_POWER_GATED_MMIO, true,
                                       16u + pipe, abs_dw, val, "dcn4/dsc-pg",
                                       "Fatal bus-hang: write to power-gated DSC domain");
                return false;
            }
            ctx->seg2[off] = val;
            return true;
        }

        /* 8. AUX0..3 FIFO engine writes */
        if (decode_pipe_block(off, SEG2_AUX0_BASE, SEG2_AUX_STRIDE, &pipe, &rel) && rel <= 6u) {
            rdna4_dcn_port_t *pt = &ctx->ports[pipe];
            switch (rel) {
                case 0u: pt->aux_ctl = val; break;
                case 1u:
                    pt->aux_sw_ctl = val;
                    if ((val & 1u) != 0u) { /* AUX_SW_GO */
                        aux_execute_transaction(ctx, pipe);
                    }
                    break;
                case 2u: /* AUX_ARB_CONTROL: bit 16 = USE_AUX_REG_REQ, bit 17 = DONE_USING */
                    if ((val & 0x00020000u) != 0u) {
                        pt->aux_arb_ctl = 0u; /* Released */
                    } else if ((val & 0x00010000u) != 0u) {
                        pt->aux_arb_ctl = 0x00010004u; /* Granted to SW (bits [3:2]=1 -> 4) */
                    } else {
                        pt->aux_arb_ctl = val;
                    }
                    break;
                case 3u: /* AUX_INTERRUPT_CONTROL: bit 1 clears DONE */
                    pt->aux_int_ctl = val;
                    if ((val & 2u) != 0u) {
                        pt->aux_sw_status &= ~1u;
                    }
                    break;
                case 6u: /* AUX_SW_DATA */
                    if ((val & 0x80000001u) == 0x80000001u) {
                        /* Auto-increment read reset */
                        pt->aux_rx_pos = 0u;
                    } else {
                        if ((val & 0x80000000u) != 0u) {
                            pt->aux_tx_len = 0u;
                        }
                        if (pt->aux_tx_len < sizeof(pt->aux_tx_buf)) {
                            pt->aux_tx_buf[pt->aux_tx_len++] = (uint8_t)((val >> 8) & 0xFFu);
                        }
                    }
                    break;
                default: break;
            }
            return true;
        }

        /* 9. HPD0..3 control writes (ACK bits) */
        if (decode_pipe_block(off, SEG2_HPD0_STATUS, SEG2_HPD_STRIDE, &pipe, &rel)) {
            if (rel == 1u) {
                rdna4_dcn_port_t *pt = &ctx->ports[pipe];
                pt->hpd_int_control = val & ~0x00100001u;
                if ((val & 0x00000001u) != 0u) pt->hpd_int_status &= ~0x00000001u;
                if ((val & 0x00100000u) != 0u) pt->hpd_int_status &= ~0x00000100u;
                ctx->seg2[SEG2_HPD0_STATUS + pipe * SEG2_HPD_STRIDE] = pt->hpd_int_status;
                ctx->seg2[off] = pt->hpd_int_control;
                return true;
            }
        }

        /* 10. DPG control */
        if (decode_pipe_block(off, SEG2_DPG0_CONTROL, SEG2_DPG_STRIDE, &pipe, &rel)) {
            ctx->seg2[off] = val;
            if (rel == 0u) {
                ctx->seg2[SEG2_DPG0_STATUS + pipe * SEG2_DPG_STRIDE] = 0u; /* DPG_DOUBLE_BUFFER_PENDING = 0 */
            }
            return true;
        }

        /* 11. ODM / OPTC registers */
        if (decode_pipe_block(off, SEG2_OPTC0_GLOBAL, SEG2_ODM_STRIDE, &pipe, &rel)) {
            if (off == SEG2_OPTC0_GLOBAL + pipe * SEG2_ODM_STRIDE) {
                uint32_t next = val;
                if ((val & 0x00001000u) != 0u) { /* OPTC_UNDERFLOW_CLEAR */
                    next &= ~0x00003400u;
                }
                ctx->seg2[off] = next;
            } else if (off == SEG2_OPTC0_SRC_SEL + pipe * SEG2_ODM_STRIDE) {
                ctx->seg2[off] = val;
                ctx->pipes[pipe].odm_combine_mode = val & 0x3u;
                ctx->pipes[pipe].odm_seg_pipes[0] = (val >> 16) & 0xFu;
                ctx->pipes[pipe].odm_seg_pipes[1] = (val >> 20) & 0xFu;
            } else if (off == SEG2_OPTC0_IN_CLK + pipe * SEG2_ODM_STRIDE) {
                ctx->seg2[off] = val | ((val & 2u) ? 4u : 0u); /* CLK_ON [2] */
            } else {
                ctx->seg2[off] = val;
            }
            return true;
        }

        /* 12. OTG0..3 registers (timing, VRR, master enable, master lock) */
        if (decode_pipe_block(off, SEG2_OTG0_BASE, SEG2_OTG_STRIDE, &pipe, &rel)) {
            rdna4_dcn_pipe_t *p = &ctx->pipes[pipe];
            ctx->seg2[off] = val;
            if (off == SEG2_OTG0_VTOTAL + pipe * SEG2_OTG_STRIDE) {
                p->otg_vtotal = (val & 0x7FFFu) + 1u;
            } else if (off == SEG2_OTG0_VTOTAL_MIN + pipe * SEG2_OTG_STRIDE) {
                p->otg_vtotal_min = (val & 0x7FFFu) + 1u;
            } else if (off == SEG2_OTG0_VTOTAL_MAX + pipe * SEG2_OTG_STRIDE) {
                p->otg_vtotal_max = (val & 0x7FFFu) + 1u;
            } else if (off == SEG2_OTG0_VTOTAL_CTRL + pipe * SEG2_OTG_STRIDE) {
                p->vrr_hw_active = ((val & 0x3u) == 0x3u); /* MIN_SEL | MAX_SEL */
                if (p->vrr_hw_active) {
                    check_fams2_vrr_conflict(ctx, pipe, abs_dw);
                }
            } else if (off == SEG2_OTG0_CONTROL + pipe * SEG2_OTG_STRIDE) {
                const bool was_en = p->otg_enabled;
                const bool master_en = (val & 1u) != 0u;
                p->otg_enabled = master_en;
                ctx->seg2[off] = master_en ? (val | 0x00010000u) : (val & ~0x00010000u);
                if (ctx->psp_smu && rdna4_smu_fams2_is_active(ctx->psp_smu)) {
                    const uint32_t bit = 1u << pipe;
                    const bool in_mask = (ctx->psp_smu->smu.fams2_stream_mask & bit) != 0u;
                    if (was_en && !master_en && in_mask) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "OTG%u disabled while armed in active FAMS2 v2.1 mask 0x%x",
                                 pipe, ctx->psp_smu->smu.fams2_stream_mask);
                        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION, true,
                                               pipe, abs_dw, val, "dcn4/fams2", msg);
                    } else if (!was_en && master_en && !in_mask) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "OTG%u enabled while FAMS2 v2.1 armed for stale mask 0x%x",
                                 pipe, ctx->psp_smu->smu.fams2_stream_mask);
                        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_FAMS2_TOPOLOGY_VIOLATION, true,
                                               pipe, abs_dw, val, "dcn4/fams2", msg);
                    }
                }
                if (master_en) {
                    if (p->vrr_hw_active) check_fams2_vrr_conflict(ctx, pipe, abs_dw);
                }
            } else if (off == SEG2_OTG0_CLK_CTRL + pipe * SEG2_OTG_STRIDE) {
                ctx->seg2[off] = (val & 1u) ? (val | 0x00000100u) : (val & ~0x00000100u);
            } else if (off == SEG2_OTG0_MASTER_LOCK + pipe * SEG2_OTG_STRIDE) {
                const bool locked = (val & 1u) != 0u;
                p->otg_master_locked = locked;
                ctx->seg2[off] = locked ? (val | 0x00000100u) : (val & ~0x00000100u);
                if (!locked) {
                    p->otg_lock_held_frames = 0u;
                    if (!p->surface_update_locked && p->domain_powered && p->surface_addr != 0u) {
                        (void)dcn4_commit_hubp_surface(ctx, pipe, false);
                    }
                    /* Commit OGAM bank on master unlock */
                    dcn4_commit_pipe_ogam(ctx, pipe);
                    /* Atomically commit 2:1 ODM partner pipe on the same master unlock */
                    if (p->odm_combine_mode == 1u) {
                        for (uint32_t s = 0u; s < 2u; ++s) {
                            const uint32_t sp = p->odm_seg_pipes[s];
                            if (sp >= RDNA4_DCN_MAX_PIPES || sp == pipe) continue;
                            rdna4_dcn_pipe_t *partner = &ctx->pipes[sp];
                            if (!partner->surface_update_locked && partner->domain_powered &&
                                partner->surface_addr != 0u) {
                                (void)dcn4_commit_hubp_surface(ctx, sp, false);
                            }
                            dcn4_commit_pipe_ogam(ctx, sp);
                        }
                    }
                }
            }
            return true;
        }

        /* 13. DIG0..3 / DP / HDMI stream & FIFO registers */
        if (decode_pipe_block(off, SEG2_DIG0_BASE, SEG2_DIG_STRIDE, &pipe, &rel)) {
            if (off == SEG2_DIG0_FIFO_CTRL0 + pipe * SEG2_DIG_STRIDE) {
                uint32_t next = val & ~0x30100000u; /* Clear RO ERROR[29:28] & RESET_DONE[20] */
                if ((val & 0x2u) != 0u) { /* DIG_FIFO_RESET */
                    next |= 0x00100000u;  /* DIG_FIFO_RESET_DONE */
                }
                ctx->seg2[off] = next;
                return true;
            }
            if (off == SEG2_DP0_VID_STREAM_CNTL + pipe * SEG2_DIG_STRIDE) {
                const bool en = (val & 1u) != 0u;
                if (en && !ctx->ports[pipe].link_trained) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "Stream enable on untrained/disconnected DP/DIG%u link", pipe);
                    rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_UNTRAINED_STREAM_EN, true,
                                           pipe, abs_dw, val, "dcn4/stream", msg);
                }
                ctx->seg2[off] = en ? (val | 0x00010000u) : (val & ~0x00010000u);
                return true;
            }
            if (off == SEG2_DIG0_BE_EN_CNTL + pipe * SEG2_DIG_STRIDE) {
                const bool en = (val & 1u) != 0u;
                if (en && !ctx->ports[pipe].link_trained) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "DIG%u backend stream enable on untrained/disconnected link", pipe);
                    rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_UNTRAINED_STREAM_EN, true,
                                           pipe, abs_dw, val, "dcn4/stream", msg);
                }
                ctx->seg2[off] = val;
                return true;
            }
            ctx->seg2[off] = val;
            return true;
        }

        ctx->seg2[off] = val;
        return true;
    }

    if (seg_idx == 3u) {
        if (off >= RDNA4_DMU_SEG3_DWORDS) return false;
        const uint32_t abs_dw = RDNA4_DMU_SEG3_BASE + off;
        uint32_t pipe = 0u, rel = 0u;

        if (decode_pipe_block(off, SEG3_MPCC0_BASE, SEG3_MPCC_STRIDE, &pipe, &rel)) {
            if (trap_if_power_gated(ctx, pipe, abs_dw, true, "MPCC")) {
                return false;
            }
            ctx->seg3[off] = val;
            if (rel == SEG3_MPCC0_TOP_SEL) {
                ctx->seg3[SEG3_MPCC0_STATUS + pipe * SEG3_MPCC_STRIDE] = ((val & 0xFu) == 0xFu) ? 5u : 0u;
            }
            if (rel == SEG3_MPCC0_MEM_PWR) {
                /* Reflect power-up state [9:8] = 0 when force=0 */
                ctx->seg3[off] = val & ~0x00000300u;
            }
            return true;
        }

        if (decode_pipe_block(off, SEG3_OGAM0_BASE, SEG3_OGAM_STRIDE, &pipe, &rel)) {
            if (trap_if_power_gated(ctx, pipe, abs_dw, true, "MPCC_OGAM")) {
                return false;
            }
            rdna4_dcn_pipe_t *p = &ctx->pipes[pipe];
            if (rel == SEG3_OGAM_REL_CONTROL) {
                p->ogam_mode_prog = val & 0x3u;
                p->ogam_bank_prog = (val >> 2) & 0x1u;
                if (!odm_owning_otg_locked(ctx, pipe)) {
                    p->ogam_mode_cur = p->ogam_mode_prog;
                    p->ogam_bank_cur = p->ogam_bank_prog;
                }
                ctx->seg3[off] = (val & ~0x00000380u) |
                                 ((p->ogam_mode_cur & 3u) << 7) |
                                 ((p->ogam_bank_cur & 1u) << 9);
            } else if (rel == SEG3_OGAM_REL_LUT_CTRL) {
                p->ogam_host_sel = (val >> 6) & 0x1u;
                ctx->seg3[off] = val;
            } else if (rel == SEG3_OGAM_REL_LUT_DATA) {
                /* Hardware Invariant: Writing into active scanning RAMA/RAMB LUT bank tears gamma! */
                if (p->ogam_mode_cur == 2u && p->ogam_host_sel == p->ogam_bank_cur) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "MPCC_OGAM%u host LUT write into live scanning bank RAM%c",
                             pipe, p->ogam_bank_cur ? 'B' : 'A');
                    rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_OGAM_ACTIVE_BANK_WRITE, true,
                                           pipe, abs_dw, p->ogam_bank_cur, "dcn4/ogam", msg);
                }
                p->ogam_lut_writes[p->ogam_host_sel & 1u]++;
                ctx->seg3[off] = val;
            } else {
                ctx->seg3[off] = val;
            }
            return true;
        }

        /* HPO_TOP_CLOCK_CONTROL: disallow gating HPO clocks while FRL charclk/PHY is active */
        if (off == DCN41_SEG3_HPO_TOP_CLOCK_CONTROL) {
            const bool char_en =
                (ctx->seg2[DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL] & DCN41_HDMICHARCLK0_EN_MASK) != 0u;
            const bool phy_en = any_port_phy_frl_enabled(ctx);
            if ((char_en || phy_en) &&
                (val & DCN41_HPO_TOP_CLK_HDMI_UNMASK) != DCN41_HPO_TOP_CLK_HDMI_UNMASK) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "Fatal clock-order: HPO_TOP_CLOCK_CONTROL (0x%x) gated while FRL active",
                         val);
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                       0u, abs_dw, val, "dcn4/hpo-clk", msg);
                return false;
            }
            ctx->seg3[off] = val;
            return true;
        }

        /* HPO HDMI stream/VPG4/link/FRL encoder MMIO: requires ungated HPO_SOCCLK */
        if (is_seg3_hpo_hdmi_block(off)) {
            const uint32_t hpo_top = ctx->seg3[DCN41_SEG3_HPO_TOP_CLOCK_CONTROL];
            if ((hpo_top & HPO_TOP_SOCCLK_UNMASK) != HPO_TOP_SOCCLK_UNMASK) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "Fatal bus-hang: HPO HDMI Seg3 write (0x%x) while HPO_SOCCLK is gated",
                         off);
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                       0u, abs_dw, hpo_top, "dcn4/hpo-clk", msg);
                return false;
            }
            if (off == DCN41_SEG3_HDMI_FRL_ENC_CONFIG) {
                if ((val & DCN41_HDMI_FRL_CFG_TRAINING_EN_MASK) != 0u) {
                    const uint32_t lanes = ((val & DCN41_HDMI_FRL_CFG_LANE_COUNT_4_MASK) != 0u) ? 4u : 3u;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        const uint32_t ltp = (val >> (16u + l * 4u)) & 0xFu;
                        if (ltp >= 8u) {
                            char msg[128];
                            snprintf(msg, sizeof(msg),
                                     "Invalid HDMI FRL LTP nibble %u on lane %u (HW uses 0..7 for LTP1..8)",
                                     ltp, l);
                            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_HPO_CLOCK_ORDER, true,
                                                   l, abs_dw, val, "dcn4/hpo-frl", msg);
                            return false;
                        }
                    }
                }
                ctx->seg3[off] = val;
                return true;
            }
            if (off == DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL) {
                uint32_t out = val & ~DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK;
                const bool char_en =
                    (ctx->seg2[DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL] & DCN41_HDMICHARCLK0_EN_MASK) != 0u;
                if ((val & DCN41_HDMI_LE_CLK_EN_MASK) != 0u && char_en &&
                    (hpo_top & HPO_TOP_HDMICHARCLK_UNMASK) == HPO_TOP_HDMICHARCLK_UNMASK) {
                    out |= DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK;
                }
                ctx->seg3[off] = out;
                return true;
            }
            if (off == DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL) {
                uint32_t out = val & ~(DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK |
                                       DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK);
                const bool stream_en =
                    (ctx->seg2[DCN41_SEG2_HDMISTREAMCLK_CNTL] & DCN41_HDMISTREAMCLK0_EN_MASK) != 0u;
                if ((val & DCN41_HDMI_SE_CLK_EN_MASK) != 0u) {
                    if ((hpo_top & HPO_TOP_DISPCLK_UNMASK) == HPO_TOP_DISPCLK_UNMASK) {
                        out |= DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK;
                    }
                    if (stream_en &&
                        (hpo_top & HPO_TOP_HDMISTREAMCLK_UNMASK) == HPO_TOP_HDMISTREAMCLK_UNMASK) {
                        out |= DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK;
                    }
                }
                ctx->seg3[off] = out;
                return true;
            }
            if (off == DCN41_SEG3_HDMI_TB_ENC_CONTROL) {
                uint32_t out = val & ~DCN41_HDMI_TB_CTRL_RESET_DONE_MASK;
                if ((val & DCN41_HDMI_TB_CTRL_RESET_MASK) != 0u) {
                    out |= DCN41_HDMI_TB_CTRL_RESET_DONE_MASK;
                }
                ctx->seg3[off] = out;
                return true;
            }
            if (off == DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) {
                uint32_t out = val & ~(DCN41_HDMI_SE_FIFO_RESET_DONE_MASK |
                                       DCN41_HDMI_SE_FIFO_STREAM_ACTIVE_MASK);
                if ((val & DCN41_HDMI_SE_FIFO_RESET_MASK) != 0u) {
                    out |= DCN41_HDMI_SE_FIFO_RESET_DONE_MASK;
                } else if ((val & DCN41_HDMI_SE_FIFO_ENABLE_MASK) != 0u) {
                    out |= DCN41_HDMI_SE_FIFO_STREAM_ACTIVE_MASK;
                }
                ctx->seg3[off] = out;
                return true;
            }
            ctx->seg3[off] = val;
            return true;
        }

        ctx->seg3[off] = val;
        return true;
    }

    return false;
}

bool rdna4_dcn4_mmio_read(rdna4_dcn4_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val) {
    if (!ctx || !out_val) return false;
    if (reg_dw >= RDNA4_DMU_SEG1_BASE && reg_dw < RDNA4_DMU_SEG1_BASE + RDNA4_DMU_SEG1_DWORDS) {
        *out_val = rdna4_dcn4_read_seg(ctx, 1u, reg_dw - RDNA4_DMU_SEG1_BASE);
        return true;
    }
    if (reg_dw >= RDNA4_DMU_SEG2_BASE && reg_dw < RDNA4_DMU_SEG2_BASE + RDNA4_DMU_SEG2_DWORDS) {
        *out_val = rdna4_dcn4_read_seg(ctx, 2u, reg_dw - RDNA4_DMU_SEG2_BASE);
        return true;
    }
    if (reg_dw >= RDNA4_DMU_SEG3_BASE && reg_dw < RDNA4_DMU_SEG3_BASE + RDNA4_DMU_SEG3_DWORDS) {
        *out_val = rdna4_dcn4_read_seg(ctx, 3u, reg_dw - RDNA4_DMU_SEG3_BASE);
        return true;
    }
    return false;
}

bool rdna4_dcn4_mmio_write(rdna4_dcn4_ctx_t *ctx, uint32_t reg_dw, uint32_t val) {
    if (!ctx) return false;
    if (reg_dw >= RDNA4_DMU_SEG1_BASE && reg_dw < RDNA4_DMU_SEG1_BASE + RDNA4_DMU_SEG1_DWORDS) {
        (void)rdna4_dcn4_write_seg(ctx, 1u, reg_dw - RDNA4_DMU_SEG1_BASE, val);
        return true;
    }
    if (reg_dw >= RDNA4_DMU_SEG2_BASE && reg_dw < RDNA4_DMU_SEG2_BASE + RDNA4_DMU_SEG2_DWORDS) {
        (void)rdna4_dcn4_write_seg(ctx, 2u, reg_dw - RDNA4_DMU_SEG2_BASE, val);
        return true;
    }
    if (reg_dw >= RDNA4_DMU_SEG3_BASE && reg_dw < RDNA4_DMU_SEG3_BASE + RDNA4_DMU_SEG3_DWORDS) {
        (void)rdna4_dcn4_write_seg(ctx, 3u, reg_dw - RDNA4_DMU_SEG3_BASE, val);
        return true;
    }
    return false;
}
