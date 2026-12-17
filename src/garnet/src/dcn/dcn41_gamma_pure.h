// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_gamma_pure.h: fixed-point DCN 4.1 hardware gamma (MPCC_OGAM)
// and post-CSC color matrix (CM_POST_CSC) encoder and per-pipe state machine.
//
// Handles macOS ColorSync ICC / Night Shift / IOFramebuffer::setGammaTable and
// setCLUTWithEntries in SDR (never used to fake SDR brightness for displays
// without hardware DDC/CI), and optional PQ-domain SDR reference-white scaling
// in HDR10 mode when configured away from the 203-nit ITU-R BT.2408 baseline.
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

/* ---- CM{0..3}_CM_CONTROL & CM_HDR_MULT_COEF (BASE_IDX = 2, stride 0x016b) ---- */
#define DCN41_CM0_CONTROL_OFF                   0x0d67u
#define DCN41_CM0_HDR_MULT_COEF_OFF             0x0dc1u
#define DCN41_CM_CONTROL_BYPASS_BIT             0x00000001u
#define DCN41_CM_HDR_MULT_MASK                  0x0007ffffu
#define DCN41_CM_HDR_MULT_ONE                   0x0001f000u  /* 1.0 in S1.6.12 FP19 */
#define DCN41_CM_HDR_MULT_203NITS               0x000194cau  /* 203/10000 in S1.6.12 FP19 */

/* ---- ST.2084 PQ OETF non-uniform log2 PWL constants ([2^-24, 2^0]) ---- */
#define DCN41_GAMMA_PQ_ACTIVE_REGIONS           24u
#define DCN41_GAMMA_PQ_KNOT_COUNT               225u
#define DCN41_E6M12_EXP_M24                     0x07000u     /* 2^-24 = (31-24)<<12 */
#define DCN41_PQ_START_SLOPE_E6M12              0x2f345u     /* PQ(2^-24) * 2^24 */

/* ---- HDR10 SDR reference white & PQ soft-shoulder bounds ---- */
#define DCN41_HDR_REFWHITE_DEFAULT_NITS         203u         /* ITU-R BT.2408 baseline */
#define DCN41_HDR_REFWHITE_MIN_NITS             80u
#define DCN41_HDR_REFWHITE_MAX_NITS             1000u
#define DCN41_HDR_SLIDER_MAX_DEFAULT_NITS       600u
#define DCN41_HDR_PEAK_DEFAULT_NITS             10000u
#define DCN41_HDR_PQ_203_U16                    38055u       /* round(65535 * PQ(203/10000)) */
#define DCN41_HDR_LOG2_203_Q16                  502355       /* round(65536 * log2(203)) */
#define DCN41_HDR_LOG2_10000_Q16                870824       /* round(65536 * log2(10000)) */

typedef enum dcn41_hdr_gamut {
    DCN41_HDR_GAMUT_P3_TO_BT2020 = 0,
    DCN41_HDR_GAMUT_BT709_TO_BT2020 = 1,
    DCN41_HDR_GAMUT_IDENTITY_BT2020 = 2
} dcn41_hdr_gamut_t;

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
    bool hdr10_fp16_active;
    dcn41_hdr_gamut_t hdr10_gamut;
    uint32_t hdr10_ref_white_nits; /* 0 or 203 = bypass; [80..1000] = PQ scale / CM_HDR_MULT */
    uint32_t hdr10_peak_nits;      /* resolved panel peak for soft shoulder (0 -> 10000) */
    bool hdr10_pq_scale_active;    /* true when MPCC_OGAM holds non-bypass HDR PQ scale LUT */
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

static inline uint32_t dcn41_cm_control_off(uint32_t pipe) {
    return DCN41_CM0_CONTROL_OFF + pipe * DCN41_CM_POST_CSC_STRIDE;
}

static inline uint32_t dcn41_cm_hdr_mult_off(uint32_t pipe) {
    return DCN41_CM0_HDR_MULT_COEF_OFF + pipe * DCN41_CM_POST_CSC_STRIDE;
}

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

/* ---- Pure-Integer Fixed HDR10 Gamut CSC & ST.2084 PQ OETF LUT ---- */

/* Build fixed S3.13 3x4 color-space matrix mapping linear Display-P3 or Rec.709
 * into linear Rec.2020 (all row sums == 8192 == 1.0 exact for neutral D65 white). */
static inline dcn41_gamma_status_t dcn41_csc_build_hdr_gamut(dcn41_hdr_gamut_t gamut,
                                                             dcn41_csc_encoded_t *out) {
    if (out == NULL) {
        return DCN41_GAMMA_ERR_NULL;
    }
    /* Exact ITU-R BT.2020 / SMPTE EG 432-1 (Display-P3 D65 -> Rec.2020 D65) S3.13 */
    static const int16_t kP3ToBt2020[DCN41_GAMMA_CSC_COEFF_COUNT] = {
        6175, 1627,  390, 0,
         375, 7715,  102, 0,
         -10,  144, 8058, 0
    };
    /* Exact ITU-R BT.2087 (Rec.709/sRGB D65 -> Rec.2020 D65) S3.13 */
    static const int16_t kBt709ToBt2020[DCN41_GAMMA_CSC_COEFF_COUNT] = {
        5140, 2697,  355, 0,
         566, 7533,   93, 0,
         134,  721, 7337, 0
    };
    static const int16_t kIdentity[DCN41_GAMMA_CSC_COEFF_COUNT] = {
        8192,    0,    0, 0,
           0, 8192,    0, 0,
           0,    0, 8192, 0
    };

    const int16_t *src = kP3ToBt2020;
    bool is_id = false;
    if (gamut == DCN41_HDR_GAMUT_BT709_TO_BT2020) {
        src = kBt709ToBt2020;
    } else if (gamut == DCN41_HDR_GAMUT_IDENTITY_BT2020) {
        src = kIdentity;
        is_id = true;
    }

    for (uint32_t i = 0u; i < DCN41_GAMMA_CSC_COEFF_COUNT; ++i) {
        out->coeff_s3_13[i] = src[i];
    }
    for (uint32_t k = 0u; k < DCN41_GAMMA_CSC_REG_COUNT; ++k) {
        const uint32_t lo = (uint32_t)(uint16_t)out->coeff_s3_13[k * 2u];
        const uint32_t hi = (uint32_t)(uint16_t)out->coeff_s3_13[k * 2u + 1u];
        out->regs[k] = lo | (hi << 16);
    }
    out->is_identity = is_id;
    out->clamped = false;
    return DCN41_GAMMA_OK;
}

/* Build non-uniform 24-stop log2 ST.2084 PQ OETF PWL LUT ([2^-24 .. 2^0]) in E6M12.
 * Pure precomputed integer table: zero runtime FP, < 0.06 10-bit LSB error from
 * 0.005 nits to 10,000 nits. */
static inline dcn41_gamma_status_t dcn41_gamma_build_pq_oetf_pwl(dcn41_gamma_pwl_t *out) {
    if (out == NULL) {
        return DCN41_GAMMA_ERR_NULL;
    }
    static const uint32_t kPqOetfE6m12[DCN41_GAMMA_PQ_KNOT_COUNT] = {
        0x17345u, 0x175dfu, 0x1783eu, 0x17a6eu, 0x17c7au, 0x1801du, 0x181d0u, 0x18360u,
        0x184d5u, 0x1877eu, 0x189e3u, 0x18c16u, 0x18e1fu, 0x190e9u, 0x19292u, 0x19416u,
        0x1957cu, 0x19803u, 0x19a45u, 0x19c51u, 0x19e33u, 0x1a0cbu, 0x1a24bu, 0x1a3a6u,
        0x1a4e4u, 0x1a71du, 0x1a912u, 0x1aad4u, 0x1ac6eu, 0x1af48u, 0x1b0e4u, 0x1b201u,
        0x1b304u, 0x1b3f3u, 0x1b4cfu, 0x1b59du, 0x1b65eu, 0x1b714u, 0x1b7c1u, 0x1b865u,
        0x1b901u, 0x1ba27u, 0x1bb35u, 0x1bc31u, 0x1bd1du, 0x1bdfbu, 0x1beccu, 0x1bf93u,
        0x1c028u, 0x1c0d9u, 0x1c17cu, 0x1c213u, 0x1c2a0u, 0x1c324u, 0x1c3a0u, 0x1c416u,
        0x1c486u, 0x1c557u, 0x1c617u, 0x1c6c8u, 0x1c76du, 0x1c807u, 0x1c898u, 0x1c922u,
        0x1c9a4u, 0x1ca95u, 0x1cb72u, 0x1cc3eu, 0x1ccfbu, 0x1cdacu, 0x1ce52u, 0x1ceefu,
        0x1cf83u, 0x1d04bu, 0x1d0c8u, 0x1d13bu, 0x1d1a5u, 0x1d208u, 0x1d265u, 0x1d2bdu,
        0x1d310u, 0x1d3a9u, 0x1d434u, 0x1d4b3u, 0x1d529u, 0x1d596u, 0x1d5fdu, 0x1d65du,
        0x1d6b8u, 0x1d75fu, 0x1d7f7u, 0x1d882u, 0x1d902u, 0x1d979u, 0x1d9e7u, 0x1da4fu,
        0x1dab1u, 0x1db0eu, 0x1db66u, 0x1dbb9u, 0x1dc09u, 0x1dc55u, 0x1dc9du, 0x1dce3u,
        0x1dd26u, 0x1dd67u, 0x1dda5u, 0x1dde1u, 0x1de1bu, 0x1de53u, 0x1de8au, 0x1debfu,
        0x1def2u, 0x1df54u, 0x1dfb1u, 0x1e005u, 0x1e02fu, 0x1e057u, 0x1e07du, 0x1e0a2u,
        0x1e0c5u, 0x1e0e7u, 0x1e108u, 0x1e127u, 0x1e146u, 0x1e163u, 0x1e180u, 0x1e19cu,
        0x1e1b6u, 0x1e1eau, 0x1e21au, 0x1e248u, 0x1e274u, 0x1e29eu, 0x1e2c6u, 0x1e2ecu,
        0x1e310u, 0x1e334u, 0x1e356u, 0x1e376u, 0x1e396u, 0x1e3b4u, 0x1e3d2u, 0x1e3eeu,
        0x1e40au, 0x1e43fu, 0x1e471u, 0x1e4a0u, 0x1e4cdu, 0x1e4f8u, 0x1e521u, 0x1e548u,
        0x1e56eu, 0x1e592u, 0x1e5b4u, 0x1e5d6u, 0x1e5f6u, 0x1e615u, 0x1e633u, 0x1e650u,
        0x1e66cu, 0x1e6a2u, 0x1e6d5u, 0x1e705u, 0x1e733u, 0x1e75eu, 0x1e788u, 0x1e7afu,
        0x1e7d5u, 0x1e7fau, 0x1e81du, 0x1e83fu, 0x1e85fu, 0x1e87eu, 0x1e89du, 0x1e8bau,
        0x1e8d6u, 0x1e90du, 0x1e940u, 0x1e970u, 0x1e99eu, 0x1e9c9u, 0x1e9f3u, 0x1ea1bu,
        0x1ea41u, 0x1ea65u, 0x1ea88u, 0x1eaaau, 0x1eacau, 0x1eae9u, 0x1eb08u, 0x1eb25u,
        0x1eb41u, 0x1eb77u, 0x1ebaau, 0x1ebdau, 0x1ec07u, 0x1ec33u, 0x1ec5cu, 0x1ec83u,
        0x1eca9u, 0x1eccdu, 0x1ecf0u, 0x1ed11u, 0x1ed31u, 0x1ed50u, 0x1ed6eu, 0x1ed8au,
        0x1eda6u, 0x1eddbu, 0x1ee0du, 0x1ee3du, 0x1ee69u, 0x1ee94u, 0x1eebcu, 0x1eee3u,
        0x1ef08u, 0x1ef2bu, 0x1ef4du, 0x1ef6eu, 0x1ef8du, 0x1efabu, 0x1efc9u, 0x1efe5u,
        0x1f000u
    };
    static const uint16_t kPqOffsets[DCN41_GAMMA_PQ_ACTIVE_REGIONS] = {
          0u,   4u,   8u,  12u,  16u,  20u,  24u,  28u,
         32u,  40u,  48u,  56u,  64u,  72u,  80u,  88u,
         96u, 112u, 128u, 144u, 160u, 176u, 192u, 208u
    };
    static const uint8_t kPqLog2Segs[DCN41_GAMMA_PQ_ACTIVE_REGIONS] = {
        2u, 2u, 2u, 2u, 2u, 2u, 2u, 2u,
        3u, 3u, 3u, 3u, 3u, 3u, 3u, 3u,
        4u, 4u, 4u, 4u, 4u, 4u, 4u, 4u
    };

    for (uint32_t c = 0u; c < 3u; ++c) {
        out->start_sample16[c] = 0u;
        out->start_cntl[c]     = DCN41_E6M12_EXP_M24;
        out->start_base[c]     = DCN41_E6M12_ZERO;
        out->start_slope[c]    = DCN41_PQ_START_SLOPE_E6M12;
        out->end_cntl1[c]      = DCN41_E6M12_ONE;
        out->end_cntl2[c]      = (uint32_t)DCN41_E6M10_ONE |
                                 ((uint32_t)DCN41_E6M10_ZERO << DCN41_MPCC_OGAM_END_SLOPE_SHIFT);
        for (uint32_t k = 0u; k < DCN41_GAMMA_PWL_ENTRIES; ++k) {
            const uint32_t code = (k < DCN41_GAMMA_PQ_KNOT_COUNT)
                                      ? kPqOetfE6m12[k]
                                      : DCN41_E6M12_ONE;
            out->lut_data[c][k] = code;
            out->base16[c][k]   = (k == DCN41_GAMMA_PWL_ENTRIES - 1u) ? 65535u : 0u;
            out->base12[c][k]   = (k == DCN41_GAMMA_PWL_ENTRIES - 1u) ? 4095u : 0u;
            out->delta16[c][k]  = 0;
        }
    }
    for (uint32_t pair = 0u; pair < DCN41_GAMMA_REGION_REG_COUNT; ++pair) {
        const uint32_t r0 = pair * 2u;
        const uint32_t r1 = r0 + 1u;
        const uint32_t off0 = (r0 < DCN41_GAMMA_PQ_ACTIVE_REGIONS) ? (uint32_t)kPqOffsets[r0] : 224u;
        const uint32_t seg0 = (r0 < DCN41_GAMMA_PQ_ACTIVE_REGIONS) ? (uint32_t)kPqLog2Segs[r0] : 0u;
        const uint32_t off1 = (r1 < DCN41_GAMMA_PQ_ACTIVE_REGIONS) ? (uint32_t)kPqOffsets[r1] : 224u;
        const uint32_t seg1 = (r1 < DCN41_GAMMA_PQ_ACTIVE_REGIONS) ? (uint32_t)kPqLog2Segs[r1] : 0u;
        out->region_regs[pair] =
            ((off0 & 0x1ffu) << DCN41_MPCC_OGAM_REG_EVEN_OFF_SHIFT) |
            ((seg0 & 0x7u)   << DCN41_MPCC_OGAM_REG_EVEN_SEG_SHIFT) |
            ((off1 & 0x1ffu) << DCN41_MPCC_OGAM_REG_ODD_OFF_SHIFT)  |
            ((seg1 & 0x7u)   << DCN41_MPCC_OGAM_REG_ODD_SEG_SHIFT);
    }
    out->is_identity        = false;
    out->channels_identical = true;
    out->src_channels       = 1u;
    out->src_count          = DCN41_GAMMA_PQ_KNOT_COUNT;
    out->src_width          = 16u;
    return DCN41_GAMMA_OK;
}

/* ---- HDR10 Reference White Clamping, S1.6.12 Gain & PQ-Domain Soft-Shoulder LUT ---- */

static inline uint32_t dcn41_hdr_refwhite_clamp(uint32_t raw_nits) {
    if (raw_nits == 0u) {
        return DCN41_HDR_REFWHITE_DEFAULT_NITS;
    }
    if (raw_nits < DCN41_HDR_REFWHITE_MIN_NITS) {
        return DCN41_HDR_REFWHITE_MIN_NITS;
    }
    if (raw_nits > DCN41_HDR_REFWHITE_MAX_NITS) {
        return DCN41_HDR_REFWHITE_MAX_NITS;
    }
    return raw_nits;
}

/* Strict runtime validator: 0 (auto/default 203) or [80..1000] nits; fails closed otherwise. */
static inline bool dcn41_hdr_refwhite_request_valid(uint32_t raw_nits) {
    return (raw_nits == 0u) ||
           (raw_nits >= DCN41_HDR_REFWHITE_MIN_NITS && raw_nits <= DCN41_HDR_REFWHITE_MAX_NITS);
}

/* Decode CTA-861-G Desired Content Max Luminance code (50 * 2^(code/32) cd/m^2). */
static inline uint32_t dcn41_hdr_cta_max_lum_to_nits(uint8_t code) {
    static const uint32_t kCtaPow2Q16[32] = {
        65536u, 66971u, 68438u, 69936u, 71468u, 73032u, 74632u, 76266u,
        77936u, 79642u, 81386u, 83169u, 84990u, 86851u, 88752u, 90696u,
        92682u, 94711u, 96785u, 98905u, 101070u, 103283u, 105545u, 107856u,
        110218u, 112631u, 115098u, 117618u, 120194u, 122825u, 125515u, 128263u
    };
    if (code == 0u) {
        return 0u;
    }
    const uint32_t oct = (uint32_t)code >> 5;
    const uint32_t rem = (uint32_t)code & 31u;
    if (oct >= 8u) {
        return DCN41_HDR_PEAK_DEFAULT_NITS;
    }
    const uint64_t scaled = (50ull * (uint64_t)kCtaPow2Q16[rem]) << oct;
    const uint64_t nits = (scaled + 32768ull) >> 16;
    return (nits > DCN41_HDR_PEAK_DEFAULT_NITS) ? DCN41_HDR_PEAK_DEFAULT_NITS : (uint32_t)nits;
}

/* Resolve effective highlight shoulder ceiling: explicit metadata > EDID CTA maxLum > 10,000 nits. */
static inline uint32_t dcn41_hdr_resolve_peak_nits(uint32_t meta_max_lum_nits,
                                                   uint8_t cta_max_lum_code,
                                                   uint32_t ref_white_nits) {
    const uint32_t eff_rw = dcn41_hdr_refwhite_clamp(ref_white_nits);
    if (meta_max_lum_nits > eff_rw && meta_max_lum_nits <= DCN41_HDR_PEAK_DEFAULT_NITS) {
        return meta_max_lum_nits;
    }
    const uint32_t cta_nits = dcn41_hdr_cta_max_lum_to_nits(cta_max_lum_code);
    if (cta_nits > eff_rw && cta_nits <= DCN41_HDR_PEAK_DEFAULT_NITS) {
        return cta_nits;
    }
    return DCN41_HDR_PEAK_DEFAULT_NITS;
}

/* Resolve upper luminance bound for the locked-HDR brightness slider ([203..600] nits). */
static inline uint32_t dcn41_hdr_resolve_slider_max_nits(uint32_t meta_max_lum_nits,
                                                         uint8_t cta_max_lum_code) {
    uint32_t panel_peak = 0u;
    if (meta_max_lum_nits > DCN41_HDR_REFWHITE_DEFAULT_NITS &&
        meta_max_lum_nits <= DCN41_HDR_PEAK_DEFAULT_NITS) {
        panel_peak = meta_max_lum_nits;
    } else {
        const uint32_t cta_nits = dcn41_hdr_cta_max_lum_to_nits(cta_max_lum_code);
        if (cta_nits > DCN41_HDR_REFWHITE_DEFAULT_NITS &&
            cta_nits <= DCN41_HDR_PEAK_DEFAULT_NITS) {
            panel_peak = cta_nits;
        }
    }
    if (panel_peak == 0u || panel_peak > DCN41_HDR_SLIDER_MAX_DEFAULT_NITS) {
        return DCN41_HDR_SLIDER_MAX_DEFAULT_NITS;
    }
    return panel_peak;
}

/* Encode (ref_white_nits / 10000.0) into 19-bit S1.6.12 CM_HDR_MULT_COEF. */
static inline uint32_t dcn41_cm_hdr_mult_for_nits(uint32_t ref_white_nits) {
    const uint32_t eff = dcn41_hdr_refwhite_clamp(ref_white_nits);
    if (eff == DCN41_HDR_REFWHITE_DEFAULT_NITS) {
        return DCN41_CM_HDR_MULT_203NITS;
    }
    const uint64_t val_q32 = ((((uint64_t)eff) << 32) + 5000ull) / 10000ull;
    return dcn41_gamma_encode_u_cfloat(val_q32, 32u, 12u) & DCN41_CM_HDR_MULT_MASK;
}

/* Fixed-point log2(1 + mant10 / 1024) in Q16.16 for mant10 in [0..1023]. */
static inline int32_t dcn41_hdr_log2_mant10_q16(uint32_t mant10) {
    static const uint32_t kLog2MantQ16[65] = {
            0u,  1466u,  2909u,  4331u,  5732u,  7112u,  8473u,  9814u,
        11136u, 12440u, 13727u, 14996u, 16248u, 17484u, 18704u, 19909u,
        21098u, 22272u, 23433u, 24579u, 25711u, 26830u, 27936u, 29029u,
        30109u, 31178u, 32234u, 33279u, 34312u, 35334u, 36346u, 37346u,
        38336u, 39316u, 40286u, 41246u, 42196u, 43137u, 44068u, 44990u,
        45904u, 46809u, 47705u, 48593u, 49472u, 50344u, 51207u, 52063u,
        52911u, 53751u, 54584u, 55410u, 56229u, 57040u, 57845u, 58643u,
        59434u, 60219u, 60997u, 61769u, 62534u, 63294u, 64047u, 64794u,
        65536u
    };
    if (mant10 >= 1024u) {
        return 65536;
    }
    const uint32_t idx = mant10 >> 4;   /* 0..63 */
    const uint32_t sub = mant10 & 15u;  /* 0..15 */
    const uint32_t lo = kLog2MantQ16[idx];
    const uint32_t hi = kLog2MantQ16[idx + 1u];
    return (int32_t)(lo + (((hi - lo) * sub + 8u) >> 4));
}

/* Fixed-point log2(x) in Q16.16 for x >= 1. */
static inline int32_t dcn41_hdr_log2_u32_q16(uint32_t x) {
    if (x <= 1u) {
        return 0;
    }
    const uint32_t e = dcn41_gamma_msb64((uint64_t)x);
    const uint32_t rem = x - (1u << e);
    const uint32_t frac16 = (e <= 16u) ? (rem << (16u - e)) : (rem >> (e - 16u));
    const uint32_t mant10 = (frac16 + 32u) >> 6;
    return (int32_t)(e << 16) + dcn41_hdr_log2_mant10_q16(mant10);
}

/* Evaluate ST.2084 PQ OETF(2^(log2_y_q16 / 65536)) as normalized 16-bit [0..65535]. */
static inline uint16_t dcn41_hdr_log2_q16_to_pq16(int32_t log2_y_q16) {
    static const uint16_t kLog2ToPq16[257] = {
           12u,    13u,    14u,    14u,    15u,    16u,    17u,    17u,    18u,    19u,
           20u,    21u,    22u,    23u,    25u,    26u,    27u,    29u,    30u,    32u,
           33u,    35u,    37u,    39u,    41u,    43u,    45u,    47u,    50u,    52u,
           55u,    58u,    61u,    64u,    68u,    71u,    75u,    79u,    83u,    87u,
           92u,    97u,   102u,   107u,   113u,   119u,   125u,   131u,   138u,   145u,
          153u,   161u,   169u,   178u,   187u,   197u,   207u,   218u,   229u,   240u,
          253u,   266u,   279u,   293u,   308u,   324u,   340u,   357u,   375u,   394u,
          414u,   434u,   456u,   478u,   502u,   526u,   552u,   579u,   607u,   636u,
          667u,   699u,   732u,   767u,   803u,   841u,   880u,   921u,   964u,  1008u,
         1055u,  1103u,  1153u,  1206u,  1260u,  1316u,  1375u,  1436u,  1499u,  1565u,
         1633u,  1704u,  1778u,  1854u,  1933u,  2015u,  2099u,  2187u,  2278u,  2372u,
         2469u,  2570u,  2674u,  2782u,  2893u,  3008u,  3126u,  3248u,  3375u,  3505u,
         3639u,  3777u,  3920u,  4067u,  4218u,  4374u,  4534u,  4699u,  4868u,  5043u,
         5222u,  5406u,  5595u,  5789u,  5988u,  6192u,  6401u,  6616u,  6836u,  7062u,
         7293u,  7529u,  7771u,  8019u,  8272u,  8532u,  8796u,  9067u,  9344u,  9626u,
         9914u, 10209u, 10509u, 10815u, 11127u, 11445u, 11770u, 12100u, 12436u, 12779u,
        13127u, 13482u, 13842u, 14209u, 14582u, 14961u, 15345u, 15736u, 16133u, 16536u,
        16944u, 17359u, 17779u, 18205u, 18637u, 19075u, 19518u, 19967u, 20422u, 20882u,
        21347u, 21818u, 22295u, 22776u, 23263u, 23754u, 24251u, 24753u, 25260u, 25771u,
        26287u, 26808u, 27333u, 27863u, 28397u, 28935u, 29478u, 30024u, 30575u, 31129u,
        31687u, 32249u, 32814u, 33383u, 33955u, 34530u, 35109u, 35690u, 36274u, 36861u,
        37451u, 38043u, 38638u, 39235u, 39834u, 40435u, 41038u, 41643u, 42250u, 42859u,
        43469u, 44080u, 44693u, 45307u, 45921u, 46537u, 47154u, 47772u, 48390u, 49008u,
        49627u, 50247u, 50866u, 51486u, 52105u, 52725u, 53344u, 53963u, 54581u, 55199u,
        55816u, 56433u, 57049u, 57664u, 58277u, 58890u, 59502u, 60112u, 60721u, 61329u,
        61935u, 62539u, 63142u, 63743u, 64342u, 64940u, 65535u
    };
    const int32_t kMinQ16 = -(32 << 16);
    if (log2_y_q16 >= 0) {
        return 65535u;
    }
    if (log2_y_q16 <= kMinQ16) {
        return 0u;
    }
    const uint64_t scaled = (uint64_t)(int64_t)(log2_y_q16 - kMinQ16) * 8ull;
    const uint32_t idx = (uint32_t)(scaled >> 16);
    const uint32_t frac = (uint32_t)(scaled & 0xffffull);
    if (idx >= 256u) {
        return 65535u;
    }
    const uint32_t lo = (uint32_t)kLog2ToPq16[idx];
    const uint32_t hi = (uint32_t)kLog2ToPq16[idx + 1u];
    const uint32_t v = lo + (((hi - lo) * frac + 32768u) >> 16);
    return (uint16_t)((v > 65535u) ? 65535u : v);
}

/*
 * Build a 256-knot uniform MPCC_OGAM PWL LUT scaling wire-format ST.2084 PQ
 * inputs from the 203-nit ITU-R BT.2408 baseline to ref_white_nits:
 * - ref_white_nits == 203: exact identity (out->is_identity = true -> BYPASS).
 * - ref_white_nits < 203: monotonic linear luminance scaling PQ((W/203)*PQ^-1(p)).
 * - ref_white_nits > 203: exact linear scaling over [0..203 nits] (203 -> W),
 *   followed by a C1 hyperbolic soft highlight shoulder converging smoothly to
 *   peak_nits (or 10,000 nits) and identity above peak_nits.
 */
static inline dcn41_gamma_status_t dcn41_gamma_build_hdr_pq_scale_pwl(
    uint32_t ref_white_nits, uint32_t peak_nits, dcn41_gamma_pwl_t *out) {
    static const int32_t kPqKnotToLog2Q16[257] = {
         -2097152,  -1603565,  -1487440,  -1416901,  -1365276,  -1324146,  -1289731,  -1259999,
         -1233730,  -1210128,  -1188648,  -1168898,  -1150588,  -1133494,  -1117444,  -1102298,
         -1087945,  -1074291,  -1061261,  -1048790,  -1036822,  -1025312,  -1014217,  -1003503,
          -993139,   -983097,   -973353,   -963885,   -954676,   -945706,   -936961,   -928426,
          -920089,   -911938,   -903962,   -896153,   -888499,   -880995,   -873631,   -866401,
          -859298,   -852316,   -845450,   -838695,   -832045,   -825496,   -819044,   -812684,
          -806413,   -800228,   -794124,   -788099,   -782150,   -776274,   -770468,   -764731,
          -759058,   -753449,   -747900,   -742411,   -736978,   -731601,   -726277,   -721005,
          -715782,   -710608,   -705481,   -700400,   -695363,   -690369,   -685416,   -680504,
          -675632,   -670797,   -666000,   -661239,   -656513,   -651821,   -647163,   -642537,
          -637942,   -633379,   -628845,   -624341,   -619865,   -615416,   -610995,   -606600,
          -602231,   -597887,   -593568,   -589273,   -585001,   -580751,   -576524,   -572319,
          -568135,   -563972,   -559829,   -555706,   -551602,   -547517,   -543451,   -539402,
          -535372,   -531359,   -527362,   -523382,   -519418,   -515470,   -511538,   -507621,
          -503718,   -499830,   -495956,   -492096,   -488249,   -484415,   -480595,   -476787,
          -472992,   -469208,   -465437,   -461677,   -457929,   -454191,   -450465,   -446749,
          -443043,   -439348,   -435662,   -431987,   -428320,   -424663,   -421015,   -417376,
          -413746,   -410124,   -406510,   -402905,   -399307,   -395717,   -392135,   -388560,
          -384992,   -381431,   -377877,   -374330,   -370789,   -367254,   -363726,   -360204,
          -356687,   -353176,   -349671,   -346172,   -342677,   -339188,   -335704,   -332224,
          -328749,   -325279,   -321814,   -318352,   -314895,   -311442,   -307992,   -304547,
          -301105,   -297667,   -294232,   -290800,   -287372,   -283946,   -280524,   -277104,
          -273687,   -270273,   -266861,   -263451,   -260044,   -256638,   -253235,   -249834,
          -246435,   -243037,   -239641,   -236246,   -232852,   -229460,   -226069,   -222680,
          -219291,   -215903,   -212515,   -209129,   -205743,   -202357,   -198972,   -195587,
          -192202,   -188817,   -185433,   -182048,   -178663,   -175277,   -171891,   -168505,
          -165118,   -161730,   -158342,   -154952,   -151562,   -148171,   -144778,   -141384,
          -137989,   -134592,   -131194,   -127794,   -124392,   -120989,   -117584,   -114176,
          -110767,   -107355,   -103941,   -100525,    -97106,    -93685,    -90261,    -86835,
           -83405,    -79973,    -76537,    -73098,    -69657,    -66211,    -62763,    -59311,
           -55855,    -52396,    -48933,    -45466,    -41995,    -38520,    -35041,    -31558,
           -28070,    -24578,    -21081,    -17580,    -14074,    -10563,     -7047,     -3526,
                0
    };
    if (out == NULL) {
        return DCN41_GAMMA_ERR_NULL;
    }
    const uint32_t eff_rw = dcn41_hdr_refwhite_clamp(ref_white_nits);
    out->start_sample16[0] = 0u;
    out->start_sample16[1] = 0u;
    out->start_sample16[2] = 0u;

    if (eff_rw == DCN41_HDR_REFWHITE_DEFAULT_NITS) {
        for (uint32_t k = 0u; k < DCN41_GAMMA_PWL_ENTRIES; ++k) {
            const uint16_t idv = (uint16_t)((((k + 1u) * 65535u) + 128u) >> 8);
            out->base16[0][k] = idv;
            out->base16[1][k] = idv;
            out->base16[2][k] = idv;
        }
        out->src_channels = 1u;
        out->src_count = DCN41_GAMMA_PWL_ENTRIES;
        out->src_width = 16u;
        dcn41_gamma_finalize_pwl(out, 2u);
        out->is_identity = true;
        return DCN41_GAMMA_OK;
    }

    const int32_t log2_rw = dcn41_hdr_log2_u32_q16(eff_rw);
    const int32_t gain_log2 = log2_rw - DCN41_HDR_LOG2_203_Q16;

    uint32_t shoulder_pP = 65535u;
    uint32_t shoulder_q0 = DCN41_HDR_PQ_203_U16;
    uint32_t shoulder_dp = 1u;
    uint32_t shoulder_dq = 1u;
    uint64_t shoulder_m0_q16 = 65536ull;
    const bool use_shoulder = (eff_rw > DCN41_HDR_REFWHITE_DEFAULT_NITS);
    if (use_shoulder) {
        const uint32_t eff_peak =
            (peak_nits > eff_rw && peak_nits <= DCN41_HDR_PEAK_DEFAULT_NITS)
                ? peak_nits
                : DCN41_HDR_PEAK_DEFAULT_NITS;
        shoulder_q0 = (uint32_t)dcn41_hdr_log2_q16_to_pq16(log2_rw - DCN41_HDR_LOG2_10000_Q16);
        shoulder_pP = (eff_peak >= DCN41_HDR_PEAK_DEFAULT_NITS)
                          ? 65535u
                          : (uint32_t)dcn41_hdr_log2_q16_to_pq16(
                                dcn41_hdr_log2_u32_q16(eff_peak) - DCN41_HDR_LOG2_10000_Q16);
        if (shoulder_pP <= shoulder_q0) {
            shoulder_pP = 65535u;
        }
        const uint32_t y_a = (uint32_t)dcn41_hdr_log2_q16_to_pq16(kPqKnotToLog2Q16[148] + gain_log2);
        const uint32_t y_b = (uint32_t)dcn41_hdr_log2_q16_to_pq16(kPqKnotToLog2Q16[149] + gain_log2);
        const uint64_t s0_q16 = (y_b > y_a) ? ((uint64_t)(y_b - y_a) * 256ull) : 65536ull;
        const uint64_t s0_clamped = (s0_q16 > 65536ull) ? s0_q16 : 65536ull;
        shoulder_dp = (shoulder_pP > DCN41_HDR_PQ_203_U16) ? (shoulder_pP - DCN41_HDR_PQ_203_U16) : 1u;
        shoulder_dq = (shoulder_pP > shoulder_q0) ? (shoulder_pP - shoulder_q0) : 1u;
        const uint64_t m0 = (s0_clamped * (uint64_t)shoulder_dp + ((uint64_t)shoulder_dq / 2ull)) /
                            (uint64_t)shoulder_dq;
        shoulder_m0_q16 = (m0 > 65536ull) ? m0 : 65536ull;
    }

    uint16_t prev = 0u;
    for (uint32_t k = 0u; k < DCN41_GAMMA_PWL_ENTRIES; ++k) {
        const uint32_t knot = k + 1u; /* 1..256 -> p = knot / 256 */
        const uint32_t p_u16 = (knot * 65535u + 128u) >> 8;
        uint32_t v = 0u;
        if (!use_shoulder || p_u16 <= DCN41_HDR_PQ_203_U16) {
            v = (uint32_t)dcn41_hdr_log2_q16_to_pq16(kPqKnotToLog2Q16[knot] + gain_log2);
        } else if (p_u16 >= shoulder_pP) {
            v = p_u16;
        } else {
            const uint64_t t_q16 = (((uint64_t)(p_u16 - DCN41_HDR_PQ_203_U16)) << 16) /
                                   (uint64_t)shoulder_dp;
            const uint64_t num = shoulder_m0_q16 * t_q16;
            const uint64_t den = 65536ull + (((shoulder_m0_q16 - 65536ull) * t_q16) >> 16);
            uint64_t u_q16 = (den != 0ull) ? (num / den) : 65536ull;
            if (u_q16 > 65536ull) {
                u_q16 = 65536ull;
            }
            v = shoulder_q0 + (uint32_t)(((uint64_t)shoulder_dq * u_q16 + 32768ull) >> 16);
            if (v > shoulder_pP) {
                v = shoulder_pP;
            }
        }
        if (v > 65535u) {
            v = 65535u;
        }
        if (v < (uint32_t)prev) {
            v = (uint32_t)prev;
        }
        prev = (uint16_t)v;
        out->base16[0][k] = prev;
        out->base16[1][k] = prev;
        out->base16[2][k] = prev;
    }

    out->src_channels = 1u;
    out->src_count = DCN41_GAMMA_PWL_ENTRIES;
    out->src_width = 16u;
    dcn41_gamma_finalize_pwl(out, 2u);
    out->is_identity = false;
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
