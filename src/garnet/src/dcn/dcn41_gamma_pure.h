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
#define DCN41_GAMMA_CSC_COEFF_COUNT   12u
#define DCN41_GAMMA_CSC_REG_COUNT     6u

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

/* S3.13 (1 sign + 2 integer + 13 fractional = 16 bits, 1.0 == 0x2000 == 8192) */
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
    /* 16-bit normalized unsigned output samples [0..65535] for R=0, G=1, B=2. */
    uint16_t base16[3][DCN41_GAMMA_PWL_ENTRIES];
    /* 12-bit quantized PWL base [0..4095] for each segment. */
    uint16_t base12[3][DCN41_GAMMA_PWL_ENTRIES];
    /* Signed 16-bit PWL delta (base16[i+1] - base16[i], 0 for last). */
    int16_t delta16[3][DCN41_GAMMA_PWL_ENTRIES];
    /* 18-bit U0.16 hardware LUT_DATA words (masked to 0x3FFFF). */
    uint32_t lut_data[3][DCN41_GAMMA_PWL_ENTRIES];
    /* 17 packed REGION_0_1 .. REGION_32_33 words mapping [0, 1] uniformly. */
    uint32_t region_regs[DCN41_GAMMA_REGION_REG_COUNT];
    /* Endpoint control registers per channel (R=0, G=1, B=2). */
    uint32_t start_cntl[3];
    uint32_t start_slope[3];
    uint32_t start_base[3];
    uint32_t end_cntl1[3];
    uint32_t end_cntl2[3];
    /* True when all 3 channels match linear identity within width tolerance. */
    bool is_identity;
    /* True when R == G == B for all 256 entries (single-pass hardware write). */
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

/* Per-pipe gamma & post-CSC state including S3 snapshot and HDR10 lock guard. */
typedef struct dcn41_gamma_pipe_state {
    bool hdr10_active;
    bool quiesced;
    bool ogam_valid;
    bool csc_valid;
    uint8_t active_ogam_bank;   /* 0 = RAMA, 1 = RAMB */
    uint8_t active_csc_bank;    /* 0 = RAMA, 1 = RAMB */
    dcn41_gamma_pwl_t last_pwl;
    dcn41_csc_encoded_t last_csc;
    uint64_t ogam_updates;
    uint64_t csc_updates;
    uint64_t bypass_switches;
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
           (1u << DCN41_MPCC_OGAM_LUT_CONFIG_MODE_SHIFT);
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
     * Map [2^-8, 2^0] = [1/256, 1.0] across 8 exponential regions:
     *   region r (0..7) has 2^r segments starting at LUT offset 2^r.
     *   Total segments = 1+2+4+8+16+32+64+128 = 255, step = exact 1/256.
     *   [0, 1/256] is interpolated by START_BASE + START_SLOPE.
     * Remaining regions 8..33 are empty (offset=255, num_segments=0).
     */
    static const uint16_t kOffsets[8] = { 1u, 2u, 4u, 8u, 16u, 32u, 64u, 128u };
    static const uint8_t  kLog2Segs[8] = { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u };

    for (uint32_t pair = 0u; pair < DCN41_GAMMA_REGION_REG_COUNT; ++pair) {
        const uint32_t r0 = pair * 2u;
        const uint32_t r1 = r0 + 1u;
        const uint32_t off0 = (r0 < 8u) ? (uint32_t)kOffsets[r0] : 255u;
        const uint32_t seg0 = (r0 < 8u) ? (uint32_t)kLog2Segs[r0] : 0u;
        const uint32_t off1 = (r1 < 8u) ? (uint32_t)kOffsets[r1] : 255u;
        const uint32_t seg1 = (r1 < 8u) ? (uint32_t)kLog2Segs[r1] : 0u;
        region_regs[pair] =
            ((off0 & 0x1ffu) << DCN41_MPCC_OGAM_REG_EVEN_OFF_SHIFT) |
            ((seg0 & 0x7u)   << DCN41_MPCC_OGAM_REG_EVEN_SEG_SHIFT) |
            ((off1 & 0x1ffu) << DCN41_MPCC_OGAM_REG_ODD_OFF_SHIFT)  |
            ((seg1 & 0x7u)   << DCN41_MPCC_OGAM_REG_ODD_SEG_SHIFT);
    }
}

static inline void dcn41_gamma_finalize_pwl(dcn41_gamma_pwl_t *out, uint32_t identity_tol) {
    bool is_id = true;
    bool all_eq = true;

    for (uint32_t i = 0u; i < DCN41_GAMMA_PWL_ENTRIES; ++i) {
        const uint32_t expected = i * 257u; /* exact linear ramp in [0..65535] */
        const uint16_t r = out->base16[0][i];
        const uint16_t g = out->base16[1][i];
        const uint16_t b = out->base16[2][i];
        if (r != g || g != b) {
            all_eq = false;
        }
        for (uint32_t c = 0u; c < 3u; ++c) {
            const uint32_t v = (uint32_t)out->base16[c][i];
            const uint32_t diff = (v >= expected) ? (v - expected) : (expected - v);
            if (diff > identity_tol) {
                is_id = false;
            }
            const uint32_t b12 = (v + 8u) >> 4;
            out->base12[c][i] = (uint16_t)((b12 > 4095u) ? 4095u : b12);
            /* 18-bit U2.16 format (0x00000 = 0.0, 0x10000 = 1.0): map [0..65535] -> [0..65536]. */
            const uint32_t u16_full = (v == 65535u) ? 0x10000u : v;
            out->lut_data[c][i] = u16_full & DCN41_MPCC_OGAM_LUT_DATA_MASK;
        }
    }

    for (uint32_t c = 0u; c < 3u; ++c) {
        for (uint32_t i = 0u; i < DCN41_GAMMA_PWL_ENTRIES; ++i) {
            if (i + 1u < DCN41_GAMMA_PWL_ENTRIES) {
                int32_t d = (int32_t)out->base16[c][i + 1u] - (int32_t)out->base16[c][i];
                if (d > 32767) d = 32767;
                if (d < -32768) d = -32768;
                out->delta16[c][i] = (int16_t)d;
            } else {
                out->delta16[c][i] = 0;
            }
        }

        /* START_SEGMENT = -8 (7-bit two's complement = 0x78) for x = 2^-8 = 1/256. */
        const uint32_t start_seg_neg8 = 0x78u;
        const uint32_t start_x = 0x00100u; /* 1/256 in U2.16 = 65536/256 = 256 */
        out->start_cntl[c] = (start_x & DCN41_MPCC_OGAM_LUT_DATA_MASK) |
                             ((start_seg_neg8 << DCN41_MPCC_OGAM_START_SEG_SHIFT) &
                              DCN41_MPCC_OGAM_START_SEG_MASK);
        out->start_base[c] = out->lut_data[c][0];
        /* Slope over [0, 1/256] saturated to 18-bit U2.16 (never wraps). */
        const uint32_t y0 = out->lut_data[c][0];
        const uint32_t y1 = out->lut_data[c][1];
        const uint32_t dy = (y1 >= y0) ? (y1 - y0) : 0u;
        uint32_t slope = dy << 8;
        if (slope > DCN41_MPCC_OGAM_LUT_DATA_MASK) {
            slope = DCN41_MPCC_OGAM_LUT_DATA_MASK;
        }
        out->start_slope[c] = slope;

        /* END_CNTL1: 18-bit output base at x = 1.0. */
        out->end_cntl1[c] = out->lut_data[c][DCN41_GAMMA_PWL_ENTRIES - 1u];
        /* END_CNTL2: END = 1.0 in U0.16 (0xFFFF), END_SLOPE = 0 (clamp above 1.0). */
        out->end_cntl2[c] = 0x0000ffffu;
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
        for (uint32_t i = 0u; i < DCN41_GAMMA_PWL_ENTRIES; ++i) {
            const uint32_t num = i * last_in;
            const uint32_t idx0 = num / 255u;
            const uint32_t rem = num % 255u;
            const uint32_t idx1 = (idx0 < last_in) ? (idx0 + 1u) : last_in;
            const uint32_t v0 =
                (uint32_t)dcn41_gamma_read_sample_u16(data, data_width, ch_base + idx0);
            const uint32_t v1 =
                (uint32_t)dcn41_gamma_read_sample_u16(data, data_width, ch_base + idx1);
            out->base16[c][i] = (uint16_t)((v0 * (255u - rem) + v1 * rem + 127u) / 255u);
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

    for (uint32_t i = 0u; i < DCN41_GAMMA_CLUT_ENTRIES; ++i) {
        out->base16[0][i] = entries[i].red;
        out->base16[1][i] = entries[i].green;
        out->base16[2][i] = entries[i].blue;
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
