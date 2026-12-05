// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_gamma_pure.h: Pure C11 fixed-point DCN 4.1 hardware gamma (MPCC_OGAM)
// and post-CSC color matrix (CM_POST_CSC) encoder and per-pipe state machine.
//
// Strictly for macOS ColorSync ICC / Night Shift / IOFramebuffer::setGammaTable
// and setCLUTWithEntries hardware correctness. Never used to fake brightness
// for displays without hardware DDC/CI.
//
// Register offsets and bitfields follow DCN 4.1.0 (dcn_4_1_0_offset.h and
// dcn_4_1_0_sh_mask.h, MIT) and fall inside src/dcn41/dcn41_allow_ranges.h.
// MPCC_OGAM LUT/endpoint values use AMD DCN unsigned custom float formats:
//   - E6M12 (18-bit: 6-bit exp bias 31 in [17:12], 12-bit mantissa in [11:0])
//   - E6M10 (16-bit: 6-bit exp bias 31 in [15:10], 10-bit mantissa in [9:0])

#ifndef GARNET_DCN41_GAMMA_PURE_H
#define GARNET_DCN41_GAMMA_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Pipeline & LUT Limits ---- */
#define DCN41_GAMMA_MAX_PIPES         4u
#define DCN41_GAMMA_PWL_ENTRIES       256u
#define DCN41_GAMMA_LUT_MIN_INPUT     2u
#define DCN41_GAMMA_LUT_MAX_INPUT     1024u
#define DCN41_GAMMA_CLUT_ENTRIES      256u
#define DCN41_GAMMA_REGION_REG_COUNT  17u
#define DCN41_GAMMA_ACTIVE_REGIONS    8u
#define DCN41_GAMMA_CSC_COEFF_COUNT   12u
#define DCN41_GAMMA_CSC_REG_COUNT     6u

/* IOFramebuffer gamma capability advertised to CoreDisplay/WindowServer:
 * raw 16-bit RGB samples, one table entry per hardware PWL knot, no header. */
#define DCN41_GAMMA_IOFB_WIDTH_BITS   16u
#define DCN41_GAMMA_IOFB_ENTRY_COUNT  DCN41_GAMMA_PWL_ENTRIES
#define DCN41_GAMMA_IOFB_HEADER_BYTES 0u
/* IOFBRedGammaScale/Green/Blue use 16.16 fixed point; 1.0 is the neutral value
 * reported before CoreDisplay programs a thermal/colour compensation scale. */
#define DCN41_GAMMA_IOFB_SCALE_ONE_Q16 0x00010000u
/* IOPixelInformation.flags capability bit exposed to CoreDisplay. */
#define DCN41_GAMMA_IOFB_PIXEL_FLAG   0x00040000u

/* ---- DCN 4.1 DMU Segment Bases (for allowlist verification) ---- */
#define DCN41_GAMMA_SEG2_IDX          2u
#define DCN41_GAMMA_SEG3_IDX          3u
#define DCN41_GAMMA_SEG2_BASE         0x000034c0u
#define DCN41_GAMMA_SEG3_BASE         0x00009000u

/* ---- MPCC{0..3}_MPCC_MEM_PWR_CTRL (BASE_IDX = 3, stride 0x15) ---- */
#define DCN41_MPCC0_MEM_PWR_CTRL_OFF            0x000du
#define DCN41_MPCC_MEM_PWR_CTRL_STRIDE          0x0015u
#define DCN41_MPCC_OGAM_MEM_PWR_FORCE_MASK      0x00000003u
#define DCN41_MPCC_OGAM_MEM_PWR_DIS_BIT         0x00000004u
#define DCN41_MPCC_OGAM_MEM_PWR_STATE_MASK      0x00000300u

/* ---- MPCC_OGAM{0..3} (BASE_IDX = 3, base 0x007e, stride 0x005e) ---- */
#define DCN41_MPCC_OGAM0_BASE_OFF               0x007eu
#define DCN41_MPCC_OGAM_STRIDE                  0x005eu

#define DCN41_MPCC_OGAM_REL_CONTROL             0x0000u
#define DCN41_MPCC_OGAM_REL_LUT_INDEX           0x0001u
#define DCN41_MPCC_OGAM_REL_LUT_DATA            0x0002u
#define DCN41_MPCC_OGAM_REL_LUT_CONTROL         0x0003u

#define DCN41_MPCC_OGAM_REL_RAMA_BASE           0x0004u
#define DCN41_MPCC_OGAM_REL_RAMB_BASE           0x0027u
#define DCN41_MPCC_OGAM_RAM_BANK_STRIDE         0x0023u

/* Relative to RAMA_BASE or RAMB_BASE */
#define DCN41_MPCC_OGAM_BANK_START_CNTL_B       0x0000u
#define DCN41_MPCC_OGAM_BANK_START_CNTL_G       0x0001u
#define DCN41_MPCC_OGAM_BANK_START_CNTL_R       0x0002u
#define DCN41_MPCC_OGAM_BANK_START_SLOPE_B      0x0003u
#define DCN41_MPCC_OGAM_BANK_START_SLOPE_G      0x0004u
#define DCN41_MPCC_OGAM_BANK_START_SLOPE_R      0x0005u
#define DCN41_MPCC_OGAM_BANK_START_BASE_B       0x0006u
#define DCN41_MPCC_OGAM_BANK_START_BASE_G       0x0007u
#define DCN41_MPCC_OGAM_BANK_START_BASE_R       0x0008u
#define DCN41_MPCC_OGAM_BANK_END_CNTL1_B        0x0009u
#define DCN41_MPCC_OGAM_BANK_END_CNTL2_B        0x000au
#define DCN41_MPCC_OGAM_BANK_END_CNTL1_G        0x000bu
#define DCN41_MPCC_OGAM_BANK_END_CNTL2_G        0x000cu
#define DCN41_MPCC_OGAM_BANK_END_CNTL1_R        0x000du
#define DCN41_MPCC_OGAM_BANK_END_CNTL2_R        0x000eu
#define DCN41_MPCC_OGAM_BANK_OFFSET_B           0x000fu
#define DCN41_MPCC_OGAM_BANK_OFFSET_G           0x0010u
#define DCN41_MPCC_OGAM_BANK_OFFSET_R           0x0011u
#define DCN41_MPCC_OGAM_BANK_REGION_0_1         0x0012u

/* MPCC_OGAM_CONTROL bitfields */
#define DCN41_MPCC_OGAM_MODE_SHIFT              0u
#define DCN41_MPCC_OGAM_MODE_MASK               0x00000003u
#define DCN41_MPCC_OGAM_MODE_BYPASS             0u
#define DCN41_MPCC_OGAM_MODE_RAM                2u
#define DCN41_MPCC_OGAM_SELECT_SHIFT            2u
#define DCN41_MPCC_OGAM_SELECT_MASK             0x00000004u
#define DCN41_MPCC_OGAM_PWL_DISABLE_SHIFT       3u
#define DCN41_MPCC_OGAM_PWL_DISABLE_MASK        0x00000008u
#define DCN41_MPCC_OGAM_MODE_CURRENT_SHIFT      7u
#define DCN41_MPCC_OGAM_MODE_CURRENT_MASK       0x00000180u
#define DCN41_MPCC_OGAM_SELECT_CURRENT_SHIFT    9u
#define DCN41_MPCC_OGAM_SELECT_CURRENT_MASK     0x00000200u

/* MPCC_OGAM_LUT_CONTROL bitfields */
#define DCN41_MPCC_OGAM_LUT_WRITE_MASK_B        0x00000001u
#define DCN41_MPCC_OGAM_LUT_WRITE_MASK_G        0x00000002u
#define DCN41_MPCC_OGAM_LUT_WRITE_MASK_R        0x00000004u
#define DCN41_MPCC_OGAM_LUT_WRITE_MASK_ALL      0x00000007u
#define DCN41_MPCC_OGAM_LUT_HOST_SEL_SHIFT      6u
#define DCN41_MPCC_OGAM_LUT_CONFIG_MODE_SHIFT   7u
/* CONFIG_MODE=0 selects adjacent-entry base-only LUT programming (DCN 3.0+/4.1). */
#define DCN41_MPCC_OGAM_LUT_CONFIG_MODE_BASE    0u

/* MPCC_OGAM_LUT_DATA / START / END / REGION bitfields */
#define DCN41_MPCC_OGAM_LUT_INDEX_MASK          0x000001ffu
#define DCN41_MPCC_OGAM_LUT_DATA_MASK           0x0003ffffu
#define DCN41_MPCC_OGAM_START_SEG_SHIFT         20u
#define DCN41_MPCC_OGAM_START_SEG_MASK          0x07f00000u
#define DCN41_MPCC_OGAM_END_SLOPE_SHIFT         16u
#define DCN41_MPCC_OGAM_REG_EVEN_OFF_SHIFT      0u
#define DCN41_MPCC_OGAM_REG_EVEN_SEG_SHIFT      12u
#define DCN41_MPCC_OGAM_REG_ODD_OFF_SHIFT       16u
#define DCN41_MPCC_OGAM_REG_ODD_SEG_SHIFT       28u

/* DCN 4.1 unsigned custom float constants (bias = 31 = 0x1F) */
#define DCN41_CFLOAT_EXP_BIAS                   31
#define DCN41_CFLOAT_EXP_MAX                    63
#define DCN41_E6M12_ZERO                        0x00000u
#define DCN41_E6M12_INV_256                     0x17000u  /* 2^-8 = (31-8)<<12 */
#define DCN41_E6M12_HALF                        0x1e000u  /* 2^-1 = (31-1)<<12 */
#define DCN41_E6M12_ONE                         0x1f000u  /* 2^0  = 31<<12     */
#define DCN41_E6M10_ZERO                        0x0000u
#define DCN41_E6M10_ONE                         0x7c00u   /* 2^0  = 31<<10     */

/* ---- CM{0..3}_CM_POST_CSC (BASE_IDX = 2, base 0x0d68, stride 0x016b) ---- */
#define DCN41_CM0_POST_CSC_BASE_OFF             0x0d68u
#define DCN41_CM_POST_CSC_STRIDE                0x016bu

#define DCN41_CM_POST_CSC_REL_CONTROL           0x0000u
#define DCN41_CM_POST_CSC_REL_RAMA_BASE         0x0001u
#define DCN41_CM_POST_CSC_REL_RAMB_BASE         0x0007u

#define DCN41_CM_POST_CSC_MODE_SHIFT            0u
#define DCN41_CM_POST_CSC_MODE_MASK             0x00000003u
#define DCN41_CM_POST_CSC_MODE_BYPASS           0u
#define DCN41_CM_POST_CSC_MODE_RAMA             1u
#define DCN41_CM_POST_CSC_MODE_RAMB             2u
#define DCN41_CM_POST_CSC_MODE_CURRENT_SHIFT    2u
#define DCN41_CM_POST_CSC_MODE_CURRENT_MASK     0x0000000cu

/* S2.13 / S3.13 (1 sign + 2 integer + 13 fractional = 16 bits, 1.0 == 0x2000 == 8192) */
#define DCN41_CSC_Q16_ONE                       65536
#define DCN41_CSC_S3_13_ONE                     8192
#define DCN41_CSC_S3_13_MIN                     (-32768)
#define DCN41_CSC_S3_13_MAX                     32767

typedef enum dcn41_gamma_status {
    DCN41_GAMMA_OK = 0,
    DCN41_GAMMA_ERR_NULL = 1,
    DCN41_GAMMA_ERR_BAD_PIPE = 2,
    DCN41_GAMMA_ERR_BAD_CHANNELS = 3,
    DCN41_GAMMA_ERR_BAD_COUNT = 4,
    DCN41_GAMMA_ERR_BAD_WIDTH = 5,
    DCN41_GAMMA_ERR_HDR10_LOCKED = 6,
    DCN41_GAMMA_ERR_QUIESCED = 7,
    DCN41_GAMMA_ERR_HW_UNAVAILABLE = 8,
    DCN41_GAMMA_ERR_HW_WRITE_FAILED = 9
} dcn41_gamma_status_t;

/* Matches macOS IOColorEntry layout (index, red, green, blue; all 16-bit). */
typedef struct dcn41_clut_entry {
    uint16_t index;
    uint16_t red;
    uint16_t green;
    uint16_t blue;
} dcn41_clut_entry_t;

/* Encoded 256-entry RGB PWL LUT for DCN 4.1 MPCC_OGAM. */
typedef struct dcn41_gamma_pwl {
    /* 16-bit normalized output at x = 0.0 (start_base) for R=0, G=1, B=2. */
    uint16_t start_sample16[3];
    /* 16-bit normalized output at x = (k + 1) / 256 for k = 0..255 (R=0, G=1, B=2). */
    uint16_t base16[3][DCN41_GAMMA_PWL_ENTRIES];
    /* 12-bit quantized PWL base [0..4095] for each knot. */
    uint16_t base12[3][DCN41_GAMMA_PWL_ENTRIES];
    /* Signed 16-bit PWL delta (base16[k+1] - base16[k], 0 for last). */
    int16_t delta16[3][DCN41_GAMMA_PWL_ENTRIES];
    /* 18-bit unsigned custom float E6M12 words written to MPCC_OGAM_LUT_DATA. */
    uint32_t lut_data[3][DCN41_GAMMA_PWL_ENTRIES];
    /* 17 packed REGION_0_1 .. REGION_32_33 words mapping [1/256, 1.0] across LUT[0..255]. */
    uint32_t region_regs[DCN41_GAMMA_REGION_REG_COUNT];
    /* Endpoint control registers per channel (R=0, G=1, B=2), E6M12 / E6M10 encoded. */
    uint32_t start_cntl[3];
    uint32_t start_slope[3];
    uint32_t start_base[3];
    uint32_t end_cntl1[3];
    uint32_t end_cntl2[3];
    /* True when all 3 channels match linear identity within width tolerance. */
    bool is_identity;
    /* True when R == G == B for start_sample and all 256 knots (single-pass HW write). */
    bool channels_identical;
    /* Original input metadata for telemetry/diagnostics. */
    uint32_t src_channels;
    uint32_t src_count;
    uint32_t src_width;
} dcn41_gamma_pwl_t;

/* Q16.16 signed input 3x4 color matrix (row-major: c11..c14, c21..c24, c31..c34). */
typedef struct dcn41_csc_matrix_q16 {
    int32_t coeff[DCN41_GAMMA_CSC_COEFF_COUNT];
} dcn41_csc_matrix_q16_t;

/* Encoded S3.13 3x4 color matrix for DCN 4.1 CM_POST_CSC. */
typedef struct dcn41_csc_encoded {
    int16_t coeff_s3_13[DCN41_GAMMA_CSC_COEFF_COUNT];
    uint32_t regs[DCN41_GAMMA_CSC_REG_COUNT];
    bool is_identity;
    bool clamped;
} dcn41_csc_encoded_t;

/* True only when every RGB output sample is zero. A real SDR curve always has
 * a non-zero endpoint; an all-zero table is the WindowServer fade-to-black
 * table and must never be replayed after HPD/DPMS/S3. */
static inline bool dcn41_gamma_pwl_is_black(const dcn41_gamma_pwl_t *pwl) {
    if (pwl == NULL) {
        return false;
    }
    for (uint32_t c = 0u; c < 3u; ++c) {
        if (pwl->start_sample16[c] != 0u) {
            return false;
        }
        for (uint32_t k = 0u; k < DCN41_GAMMA_PWL_ENTRIES; ++k) {
            if (pwl->base16[c][k] != 0u) {
                return false;
            }
        }
    }
    return true;
}

static inline bool dcn41_csc_is_black(const dcn41_csc_encoded_t *csc) {
    if (csc == NULL) {
        return false;
    }
    for (uint32_t i = 0u; i < DCN41_GAMMA_CSC_COEFF_COUNT; ++i) {
        if (csc->coeff_s3_13[i] != 0) {
            return false;
        }
    }
    return true;
}

/* Per-pipe gamma & post-CSC state including S3 snapshot and HDR10 lock guard. */
typedef struct dcn41_gamma_pipe_state {
    bool hdr10_active;
    bool quiesced;
    bool ogam_valid;            /* last_pwl holds a non-black SDR LUT */
    bool csc_valid;             /* last_csc holds a non-black SDR matrix */
    bool ogam_black;            /* most recent submitted LUT was all-zero */
    bool csc_black;             /* most recent submitted matrix was all-zero */
    uint8_t active_ogam_bank;   /* 0 = RAMA, 1 = RAMB */
    uint8_t active_csc_bank;    /* 0 = RAMA, 1 = RAMB */
    dcn41_gamma_pwl_t last_pwl;
    dcn41_csc_encoded_t last_csc;
    uint64_t ogam_updates;
    uint64_t csc_updates;
    uint64_t bypass_switches;
    uint64_t black_fades;
    uint64_t hpd_resets;
    uint64_t hdr10_refusals;
    uint64_t s3_restores;
} dcn41_gamma_pipe_state_t;

/* ---- Offset Helpers ---- */

static inline uint32_t dcn41_mpcc_mem_pwr_ctrl_off(uint32_t pipe) {
    return DCN41_MPCC0_MEM_PWR_CTRL_OFF + pipe * DCN41_MPCC_MEM_PWR_CTRL_STRIDE;
}

static inline uint32_t dcn41_mpcc_ogam_off(uint32_t pipe, uint32_t rel) {
    return DCN41_MPCC_OGAM0_BASE_OFF + pipe * DCN41_MPCC_OGAM_STRIDE + rel;
}

static inline uint32_t dcn41_mpcc_ogam_bank_off(uint32_t pipe, uint8_t bank, uint32_t bank_rel) {
    const uint32_t bank_base = (bank == 0u) ? DCN41_MPCC_OGAM_REL_RAMA_BASE
                                            : DCN41_MPCC_OGAM_REL_RAMB_BASE;
    return dcn41_mpcc_ogam_off(pipe, bank_base + bank_rel);
}

static inline uint32_t dcn41_cm_post_csc_off(uint32_t pipe, uint32_t rel) {
    return DCN41_CM0_POST_CSC_BASE_OFF + pipe * DCN41_CM_POST_CSC_STRIDE + rel;
}

static inline uint32_t dcn41_cm_post_csc_bank_off(uint32_t pipe, uint8_t bank, uint32_t reg_idx) {
    const uint32_t bank_base = (bank == 0u) ? DCN41_CM_POST_CSC_REL_RAMA_BASE
                                            : DCN41_CM_POST_CSC_REL_RAMB_BASE;
    return dcn41_cm_post_csc_off(pipe, bank_base + reg_idx);
}

/* ---- Pure-Integer DCN Custom Float Encoders (E6M12 and E6M10) ---- */

static inline uint32_t dcn41_gamma_msb64(uint64_t v) {
    uint32_t bit = 0u;
    if ((v >> 32) != 0u) { v >>= 32; bit += 32u; }
    if ((v >> 16) != 0u) { v >>= 16; bit += 16u; }
    if ((v >> 8)  != 0u) { v >>= 8;  bit += 8u;  }
    if ((v >> 4)  != 0u) { v >>= 4;  bit += 4u;  }
    if ((v >> 2)  != 0u) { v >>= 2;  bit += 2u;  }
    if ((v >> 1)  != 0u) { bit += 1u; }
    return bit;
}

/*
 * Encode unsigned fixed-point value (val / 2^frac_bits) into AMD DCN unsigned
 * custom float E6M<mant_bits> (6-bit biased exponent, bias = 31).
 */
static inline uint32_t dcn41_gamma_encode_u_cfloat(uint64_t val,
                                                   uint32_t frac_bits,
                                                   uint32_t mant_bits) {
    if (val == 0u) {
        return 0u;
    }

    const uint32_t msb = dcn41_gamma_msb64(val);
    int32_t exp_biased = (int32_t)msb - (int32_t)frac_bits + DCN41_CFLOAT_EXP_BIAS;
    if (exp_biased <= 0) {
        return 0u;
    }

    const uint64_t mant_one = 1ull << mant_bits;
    const uint64_t mant_mask = mant_one - 1ull;
    uint64_t mant = 0u;

    if (msb > mant_bits) {
        const uint32_t shift = msb - mant_bits;
        /* Round-half-up on the fractional bits dropped below mant_bits. */
        const uint64_t rounded = (val >> shift) + ((val >> (shift - 1u)) & 1ull);
        if (rounded >= (mant_one << 1)) {
            mant = 0u;
            exp_biased += 1;
        } else {
            mant = rounded & mant_mask;
        }
    } else {
        mant = (val << (mant_bits - msb)) & mant_mask;
    }

    if (exp_biased >= DCN41_CFLOAT_EXP_MAX) {
        return ((uint32_t)DCN41_CFLOAT_EXP_MAX << mant_bits) | (uint32_t)mant_mask;
    }

    return (((uint32_t)exp_biased) << mant_bits) | (uint32_t)mant;
}

static inline uint32_t dcn41_gamma_q24_to_e6m12(uint64_t val_q24) {
    return dcn41_gamma_encode_u_cfloat(val_q24, 24u, 12u) & DCN41_MPCC_OGAM_LUT_DATA_MASK;
}

static inline uint16_t dcn41_gamma_q24_to_e6m10(uint64_t val_q24) {
    return (uint16_t)(dcn41_gamma_encode_u_cfloat(val_q24, 24u, 10u) & 0xffffu);
}

/* Convert normalized 16-bit unsigned sample [0..65535] -> [0.0..1.0] in Q24. */
static inline uint64_t dcn41_gamma_u16_to_q24(uint16_t v) {
    if (v == 0u) {
        return 0u;
    }
    if (v == 65535u) {
        return 1ull << 24;
    }
    return ((((uint64_t)v) << 24) + 32767ull) / 65535ull;
}

static inline uint32_t dcn41_gamma_u16_to_e6m12(uint16_t v) {
    return dcn41_gamma_q24_to_e6m12(dcn41_gamma_u16_to_q24(v));
}

/* ---- Bank Ping-Pong Selection Helpers ---- */

static inline uint8_t dcn41_gamma_choose_inactive_ogam_bank(uint32_t ogam_control_reg) {
    const uint32_t cur_mode = (ogam_control_reg & DCN41_MPCC_OGAM_MODE_CURRENT_MASK) >>
                              DCN41_MPCC_OGAM_MODE_CURRENT_SHIFT;
    const uint32_t cur_sel = (ogam_control_reg & DCN41_MPCC_OGAM_SELECT_CURRENT_MASK) >>
                             DCN41_MPCC_OGAM_SELECT_CURRENT_SHIFT;
    if (cur_mode == DCN41_MPCC_OGAM_MODE_RAM && cur_sel == 0u) {
        return 1u; /* RAM A is live; program RAM B. */
    }
    return 0u; /* Bypass or RAM B is live; program RAM A. */
}

static inline uint8_t dcn41_gamma_choose_inactive_csc_bank(uint32_t csc_control_reg) {
    const uint32_t cur_mode = (csc_control_reg & DCN41_CM_POST_CSC_MODE_CURRENT_MASK) >>
                              DCN41_CM_POST_CSC_MODE_CURRENT_SHIFT;
    if (cur_mode == DCN41_CM_POST_CSC_MODE_RAMA) {
        return 1u; /* RAM A is live; program RAM B. */
    }
    return 0u; /* Bypass or RAM B is live; program RAM A. */
}

static inline uint32_t dcn41_gamma_make_ogam_control(bool bypass, uint8_t bank) {
    if (bypass) {
        return DCN41_MPCC_OGAM_MODE_BYPASS;
    }
    return (DCN41_MPCC_OGAM_MODE_RAM << DCN41_MPCC_OGAM_MODE_SHIFT) |
           (((uint32_t)(bank & 1u)) << DCN41_MPCC_OGAM_SELECT_SHIFT);
}

static inline uint32_t dcn41_gamma_make_lut_control(uint8_t bank, uint32_t color_mask) {
    return (color_mask & DCN41_MPCC_OGAM_LUT_WRITE_MASK_ALL) |
           (((uint32_t)(bank & 1u)) << DCN41_MPCC_OGAM_LUT_HOST_SEL_SHIFT) |
           (DCN41_MPCC_OGAM_LUT_CONFIG_MODE_BASE << DCN41_MPCC_OGAM_LUT_CONFIG_MODE_SHIFT);
}

static inline uint32_t dcn41_gamma_make_csc_control(bool bypass, uint8_t bank) {
    if (bypass) {
        return DCN41_CM_POST_CSC_MODE_BYPASS;
    }
    return (bank == 0u) ? DCN41_CM_POST_CSC_MODE_RAMA : DCN41_CM_POST_CSC_MODE_RAMB;
}

/* ---- Input Validation ---- */

static inline dcn41_gamma_status_t dcn41_gamma_validate_table(uint32_t channel_count,
                                                              uint32_t data_count,
                                                              uint32_t data_width,
                                                              const void *data) {
    if (data == NULL) {
        return DCN41_GAMMA_ERR_NULL;
    }
    if (channel_count != 1u && channel_count != 3u) {
        return DCN41_GAMMA_ERR_BAD_CHANNELS;
    }
    if (data_count < DCN41_GAMMA_LUT_MIN_INPUT || data_count > DCN41_GAMMA_LUT_MAX_INPUT) {
        return DCN41_GAMMA_ERR_BAD_COUNT;
    }
    if (data_width != 8u && data_width != 10u && data_width != 12u && data_width != 16u) {
        return DCN41_GAMMA_ERR_BAD_WIDTH;
    }
    return DCN41_GAMMA_OK;
}

static inline dcn41_gamma_status_t dcn41_gamma_validate_clut(const dcn41_clut_entry_t *entries,
                                                             uint32_t entry_count) {
    if (entries == NULL) {
        return DCN41_GAMMA_ERR_NULL;
    }
    if (entry_count != DCN41_GAMMA_CLUT_ENTRIES) {
        return DCN41_GAMMA_ERR_BAD_COUNT;
    }
    return DCN41_GAMMA_OK;
}

/* ---- Pure-Integer Gamma Resampling & PWL Encoding ---- */

static inline uint16_t dcn41_gamma_read_sample_u16(const void *data,
                                                   uint32_t data_width,
                                                   uint32_t flat_index) {
    uint32_t raw = 0u;
    uint32_t max_val = 65535u;
    if (data_width == 8u) {
        const uint8_t *p8 = (const uint8_t *)data;
        return (uint16_t)((uint32_t)p8[flat_index] * 257u);
    }
    const uint16_t *p16 = (const uint16_t *)data;
    raw = (uint32_t)p16[flat_index];
    if (data_width == 16u) {
        return (uint16_t)raw;
    }
    max_val = (1u << data_width) - 1u; /* 1023 for 10-bit, 4095 for 12-bit */
    if (raw > max_val) {
        raw = max_val;
    }
    return (uint16_t)((raw * 65535u + (max_val / 2u)) / max_val);
}

static inline void dcn41_gamma_build_uniform_regions(uint32_t region_regs[DCN41_GAMMA_REGION_REG_COUNT]) {
    /*
     * Map [2^-8, 2^0] = [1/256, 1.0] across 8 exponential regions with exact 1/256
     * segment spacing using all 256 LUT knots LUT[0..255] = f(1/256)..f(256/256):
     *   Region 0: offset=0,   2^0=1   seg -> knots [0..1]     ([1/256, 2/256])
     *   Region 1: offset=1,   2^1=2   seg -> knots [1..3]     ([2/256, 4/256])
     *   Region 2: offset=3,   2^2=4   seg -> knots [3..7]     ([4/256, 8/256])
     *   Region 3: offset=7,   2^3=8   seg -> knots [7..15]    ([8/256, 16/256])
     *   Region 4: offset=15,  2^4=16  seg -> knots [15..31]   ([16/256, 32/256])
     *   Region 5: offset=31,  2^5=32  seg -> knots [31..63]   ([32/256, 64/256])
     *   Region 6: offset=63,  2^6=64  seg -> knots [63..127]  ([64/256, 128/256])
     *   Region 7: offset=127, 2^7=128 seg -> knots [127..255] ([128/256, 256/256])
     * Every referenced knot lies strictly inside [0..255]; [0, 1/256] is covered by
     * START_BASE = f(0) and START_SLOPE = (f(1/256) - f(0)) * 256.
     */
    static const uint16_t kOffsets[DCN41_GAMMA_ACTIVE_REGIONS] = {
        0u, 1u, 3u, 7u, 15u, 31u, 63u, 127u
    };
    static const uint8_t kLog2Segs[DCN41_GAMMA_ACTIVE_REGIONS] = {
        0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u
    };

    for (uint32_t pair = 0u; pair < DCN41_GAMMA_REGION_REG_COUNT; ++pair) {
        const uint32_t r0 = pair * 2u;
        const uint32_t r1 = r0 + 1u;
        const uint32_t off0 = (r0 < DCN41_GAMMA_ACTIVE_REGIONS) ? (uint32_t)kOffsets[r0] : 255u;
        const uint32_t seg0 = (r0 < DCN41_GAMMA_ACTIVE_REGIONS) ? (uint32_t)kLog2Segs[r0] : 0u;
        const uint32_t off1 = (r1 < DCN41_GAMMA_ACTIVE_REGIONS) ? (uint32_t)kOffsets[r1] : 255u;
        const uint32_t seg1 = (r1 < DCN41_GAMMA_ACTIVE_REGIONS) ? (uint32_t)kLog2Segs[r1] : 0u;
        region_regs[pair] =
            ((off0 & 0x1ffu) << DCN41_MPCC_OGAM_REG_EVEN_OFF_SHIFT) |
            ((seg0 & 0x7u)   << DCN41_MPCC_OGAM_REG_EVEN_SEG_SHIFT) |
            ((off1 & 0x1ffu) << DCN41_MPCC_OGAM_REG_ODD_OFF_SHIFT)  |
            ((seg1 & 0x7u)   << DCN41_MPCC_OGAM_REG_ODD_SEG_SHIFT);
    }
}

static inline void dcn41_gamma_finalize_pwl(dcn41_gamma_pwl_t *out, uint32_t identity_tol) {
    bool is_id = true;
    bool all_eq = (out->start_sample16[0] == out->start_sample16[1] &&
                   out->start_sample16[1] == out->start_sample16[2]);

    for (uint32_t c = 0u; c < 3u; ++c) {
        if ((uint32_t)out->start_sample16[c] > identity_tol) {
            is_id = false;
        }
    }

    for (uint32_t k = 0u; k < DCN41_GAMMA_PWL_ENTRIES; ++k) {
        /* Knot k represents x = (k + 1) / 256 in [0..65535]. */
        const uint32_t expected = (((k + 1u) * 65535u) + 128u) >> 8;
        const uint16_t r = out->base16[0][k];
        const uint16_t g = out->base16[1][k];
        const uint16_t b = out->base16[2][k];
        if (r != g || g != b) {
            all_eq = false;
        }
        for (uint32_t c = 0u; c < 3u; ++c) {
            const uint32_t v = (uint32_t)out->base16[c][k];
            const uint32_t diff = (v >= expected) ? (v - expected) : (expected - v);
            if (diff > identity_tol) {
                is_id = false;
            }
            const uint32_t b12 = (v + 8u) >> 4;
            out->base12[c][k] = (uint16_t)((b12 > 4095u) ? 4095u : b12);
            out->lut_data[c][k] = dcn41_gamma_u16_to_e6m12(out->base16[c][k]);
        }
    }

    for (uint32_t c = 0u; c < 3u; ++c) {
        for (uint32_t k = 0u; k < DCN41_GAMMA_PWL_ENTRIES; ++k) {
            if (k + 1u < DCN41_GAMMA_PWL_ENTRIES) {
                int32_t d = (int32_t)out->base16[c][k + 1u] - (int32_t)out->base16[c][k];
                if (d > 32767) d = 32767;
                if (d < -32768) d = -32768;
                out->delta16[c][k] = (int16_t)d;
            } else {
                out->delta16[c][k] = 0;
            }
        }

        /*
         * START_CNTL: EXP_REGION_START = E6M12(2^-8) = 0x17000,
         * EXP_REGION_START_SEGMENT = 0 (starts at region 0 / LUT[0]).
         */
        out->start_cntl[c] = DCN41_E6M12_INV_256;
        out->start_base[c] = dcn41_gamma_u16_to_e6m12(out->start_sample16[c]);

        /* Slope over [0, 1/256] = (f(1/256) - f(0)) * 256, encoded in E6M12. */
        const uint32_t y0 = (uint32_t)out->start_sample16[c];
        const uint32_t y1 = (uint32_t)out->base16[c][0];
        if (y1 > y0) {
            const uint64_t dy = (uint64_t)(y1 - y0);
            const uint64_t slope_q24 = (((dy << 32) + 32767ull) / 65535ull);
            out->start_slope[c] = dcn41_gamma_q24_to_e6m12(slope_q24);
        } else {
            out->start_slope[c] = DCN41_E6M12_ZERO;
        }

        /* END_CNTL1: E6M12 output base at x = 1.0 (matches LUT[255]). */
        out->end_cntl1[c] = out->lut_data[c][DCN41_GAMMA_PWL_ENTRIES - 1u];
        /* END_CNTL2: EXP_REGION_END = E6M10(1.0) = 0x7C00, END_SLOPE = E6M10(0.0) = 0. */
        out->end_cntl2[c] = (uint32_t)DCN41_E6M10_ONE |
                            ((uint32_t)DCN41_E6M10_ZERO << DCN41_MPCC_OGAM_END_SLOPE_SHIFT);
    }

    dcn41_gamma_build_uniform_regions(out->region_regs);
    out->is_identity = is_id;
    out->channels_identical = all_eq;
}

static inline dcn41_gamma_status_t dcn41_gamma_encode_table(uint32_t channel_count,
                                                            uint32_t data_count,
                                                            uint32_t data_width,
                                                            const void *data,
                                                            dcn41_gamma_pwl_t *out) {
    if (out == NULL) {
        return DCN41_GAMMA_ERR_NULL;
    }
    const dcn41_gamma_status_t vst =
        dcn41_gamma_validate_table(channel_count, data_count, data_width, data);
    if (vst != DCN41_GAMMA_OK) {
        return vst;
    }

    const uint32_t last_in = data_count - 1u;
    for (uint32_t c = 0u; c < 3u; ++c) {
        const uint32_t src_ch = (channel_count == 1u) ? 0u : c;
        const uint32_t ch_base = src_ch * data_count;
        out->start_sample16[c] = dcn41_gamma_read_sample_u16(data, data_width, ch_base);
        for (uint32_t k = 0u; k < DCN41_GAMMA_PWL_ENTRIES; ++k) {
            /* Resample f((k + 1) / 256) from [0 .. last_in]. */
            const uint32_t num = (k + 1u) * last_in;
            const uint32_t idx0 = num >> 8;
            const uint32_t rem = num & 0xffu;
            const uint32_t idx1 = (idx0 < last_in) ? (idx0 + 1u) : last_in;
            const uint32_t v0 =
                (uint32_t)dcn41_gamma_read_sample_u16(data, data_width, ch_base + idx0);
            const uint32_t v1 =
                (uint32_t)dcn41_gamma_read_sample_u16(data, data_width, ch_base + idx1);
            out->base16[c][k] = (uint16_t)((v0 * (256u - rem) + v1 * rem + 128u) >> 8);
        }
    }

    /* Tight per-width identity tolerance so 1-LSB edits are never falsely bypassed. */
    uint32_t tol = 2u;
    if (data_width == 8u) {
        tol = 128u;
    } else if (data_width == 10u) {
        tol = 34u;
    } else if (data_width == 12u) {
        tol = 10u;
    } else {
        tol = 2u;
    }

    out->src_channels = channel_count;
    out->src_count = data_count;
    out->src_width = data_width;
    dcn41_gamma_finalize_pwl(out, tol);
    return DCN41_GAMMA_OK;
}

static inline dcn41_gamma_status_t dcn41_gamma_encode_clut(const dcn41_clut_entry_t *entries,
                                                           uint32_t entry_count,
                                                           dcn41_gamma_pwl_t *out) {
    if (out == NULL) {
        return DCN41_GAMMA_ERR_NULL;
    }
    const dcn41_gamma_status_t vst = dcn41_gamma_validate_clut(entries, entry_count);
    if (vst != DCN41_GAMMA_OK) {
        return vst;
    }

    const uint32_t last_in = DCN41_GAMMA_CLUT_ENTRIES - 1u;
    out->start_sample16[0] = entries[0].red;
    out->start_sample16[1] = entries[0].green;
    out->start_sample16[2] = entries[0].blue;

    for (uint32_t k = 0u; k < DCN41_GAMMA_PWL_ENTRIES; ++k) {
        const uint32_t num = (k + 1u) * last_in;
        const uint32_t idx0 = num >> 8;
        const uint32_t rem = num & 0xffu;
        const uint32_t idx1 = (idx0 < last_in) ? (idx0 + 1u) : last_in;

        const uint32_t r0 = entries[idx0].red,   r1 = entries[idx1].red;
        const uint32_t g0 = entries[idx0].green, g1 = entries[idx1].green;
        const uint32_t b0 = entries[idx0].blue,  b1 = entries[idx1].blue;

        out->base16[0][k] = (uint16_t)((r0 * (256u - rem) + r1 * rem + 128u) >> 8);
        out->base16[1][k] = (uint16_t)((g0 * (256u - rem) + g1 * rem + 128u) >> 8);
        out->base16[2][k] = (uint16_t)((b0 * (256u - rem) + b1 * rem + 128u) >> 8);
    }

    out->src_channels = 3u;
    out->src_count = DCN41_GAMMA_CLUT_ENTRIES;
    out->src_width = 16u;
    dcn41_gamma_finalize_pwl(out, 2u);
    return DCN41_GAMMA_OK;
}

/* ---- Pure-Integer 3x4 S3.13 CM_POST_CSC Encoder ---- */

static inline dcn41_gamma_status_t dcn41_csc_encode_s3_13(const dcn41_csc_matrix_q16_t *in,
                                                          dcn41_csc_encoded_t *out) {
    if (in == NULL || out == NULL) {
        return DCN41_GAMMA_ERR_NULL;
    }

    bool is_id = true;
    bool clamped = false;

    for (uint32_t i = 0u; i < DCN41_GAMMA_CSC_COEFF_COUNT; ++i) {
        const int64_t v = (int64_t)in->coeff[i];
        /* Round-half-away-from-zero conversion from Q16.16 to S3.13 (shift right by 3). */
        int64_t s = (v >= 0) ? ((v + 4) >> 3) : -(((-v) + 4) >> 3);
        if (s > DCN41_CSC_S3_13_MAX) {
            s = DCN41_CSC_S3_13_MAX;
            clamped = true;
        } else if (s < DCN41_CSC_S3_13_MIN) {
            s = DCN41_CSC_S3_13_MIN;
            clamped = true;
        }
        out->coeff_s3_13[i] = (int16_t)s;

        /* Diagonal indices in 3x4 row-major are 0 (c11), 5 (c22), 10 (c33). */
        const int16_t expected = (i == 0u || i == 5u || i == 10u) ? (int16_t)DCN41_CSC_S3_13_ONE : 0;
        if (out->coeff_s3_13[i] != expected) {
            is_id = false;
        }
    }

    for (uint32_t k = 0u; k < DCN41_GAMMA_CSC_REG_COUNT; ++k) {
        const uint32_t lo = (uint32_t)(uint16_t)out->coeff_s3_13[k * 2u];
        const uint32_t hi = (uint32_t)(uint16_t)out->coeff_s3_13[k * 2u + 1u];
        out->regs[k] = lo | (hi << 16);
    }

    out->is_identity = is_id;
    out->clamped = clamped;
    return DCN41_GAMMA_OK;
}

static inline void dcn41_gamma_pipe_state_init(dcn41_gamma_pipe_state_t *st) {
    if (st == NULL) {
        return;
    }
    uint8_t *p = (uint8_t *)st;
    for (size_t i = 0u; i < sizeof(*st); ++i) {
        p[i] = 0u;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_DCN41_GAMMA_PURE_H */
