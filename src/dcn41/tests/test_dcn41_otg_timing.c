/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet contributors */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dcn41.h"
#include "dcn41_otg_timing.h"

static unsigned g_checks = 0u;
static unsigned g_failures = 0u;

#define EXPECT_TRUE(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define EXPECT_EQ_U64(got, exp) do { \
    uint64_t _got = (uint64_t)(got); \
    uint64_t _exp = (uint64_t)(exp); \
    g_checks++; \
    if (_got != _exp) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == 0x%llx (expected 0x%llx)\n", \
                __FILE__, __LINE__, #got, \
                (unsigned long long)_got, (unsigned long long)_exp); \
    } \
} while (0)

#define EXPECT_EQ_INT(got, exp) do { \
    int _got = (int)(got); \
    int _exp = (int)(exp); \
    g_checks++; \
    if (_got != _exp) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == %d (expected %d)\n", \
                __FILE__, __LINE__, #got, _got, _exp); \
    } \
} while (0)

#define MOCK_MMIO_DWORDS 0x10000u
#define MOCK_LOG_CAP     256u

struct mmio_op {
    char     kind;
    uint32_t addr;
    uint32_t val;
};

struct mock_hw {
    uint32_t       regs[MOCK_MMIO_DWORDS];
    struct mmio_op log[MOCK_LOG_CAP];
    uint32_t       nops;
};

static const uint32_t k_std_segs[DCN41_NUM_SEGS] = {
    0x00000012u, 0x000000c0u, 0x000034c0u, 0x00009000u, 0x02403c00u
};

static const uint32_t k_w_offsets[DCN41_TIMING_W_COUNT] = {
    0x1b2au, 0x1b2cu, 0x1b2bu, 0x1b2du, 0x1b2fu, 0x1b30u, 0x1b31u,
    0x1b39u, 0x1b38u, 0x1b3au, 0x1b2eu, 0x1b85u, 0x1b86u, 0x1b87u
};

static const uint32_t k_r_offsets[DCN41_TIMING_R_COUNT] = {
    0x1b43u, 0x1b33u, 0x1b45u, 0x1b55u, 0x1b8eu, 0x1b89u
};

static uint32_t hw_rreg(void *ctx, uint32_t addr)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;
    uint32_t val = (addr < MOCK_MMIO_DWORDS) ? hw->regs[addr] : 0xffffffffu;
    if (hw->nops < MOCK_LOG_CAP) {
        hw->log[hw->nops].kind = 'R';
        hw->log[hw->nops].addr = addr;
        hw->log[hw->nops].val = val;
    }
    hw->nops++;
    return val;
}

static void hw_wreg(void *ctx, uint32_t addr, uint32_t val)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;
    if (addr < MOCK_MMIO_DWORDS) {
        hw->regs[addr] = val;
    }
    if (hw->nops < MOCK_LOG_CAP) {
        hw->log[hw->nops].kind = 'W';
        hw->log[hw->nops].addr = addr;
        hw->log[hw->nops].val = val;
    }
    hw->nops++;
}

static void hw_udelay(void *ctx, uint32_t us)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;
    if (hw->nops < MOCK_LOG_CAP) {
        hw->log[hw->nops].kind = 'D';
        hw->log[hw->nops].addr = 0u;
        hw->log[hw->nops].val = us;
    }
    hw->nops++;
}

static uint32_t lcg_next(uint32_t *state)
{
    *state = (*state * 1664525u) + 1013904223u;
    return *state;
}

static void test_offset_and_name_tables(void)
{
    for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_W_COUNT; i++) {
        const char *nm = dcn41_timing_w_name(i);
        uint32_t off = dcn41_timing_w_offset(i);
        EXPECT_EQ_U64(off, k_w_offsets[i]);
        EXPECT_EQ_U64(0x34c0u + off, 0x34c0u + k_w_offsets[i]);
        EXPECT_TRUE(nm != NULL && strcmp(nm, "?") != 0);
    }
    for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_R_COUNT; i++) {
        const char *nm = dcn41_timing_r_name(i);
        uint32_t off = dcn41_timing_r_offset(i);
        EXPECT_EQ_U64(off, k_r_offsets[i]);
        EXPECT_EQ_U64(0x34c0u + off, 0x34c0u + k_r_offsets[i]);
        EXPECT_TRUE(nm != NULL && strcmp(nm, "?") != 0);
    }

    /* Pipe 1 stride +0x80 cross-check against dcn41_regs.h */
    EXPECT_EQ_U64(DCN41_OTG_OTG_H_TOTAL(1u) - DCN41_OTG_OTG_H_TOTAL(0u), 0x80u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_V_TOTAL(1u) - DCN41_OTG_OTG_V_TOTAL(0u), 0x80u);

    /* Out-of-range sentinel returns */
    EXPECT_EQ_U64(dcn41_timing_w_offset(DCN41_TIMING_W_COUNT), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_timing_r_offset(DCN41_TIMING_R_COUNT), DCN41_BAD_OFFSET);
    EXPECT_TRUE(strcmp(dcn41_timing_w_name(DCN41_TIMING_W_COUNT), "?") == 0);
    EXPECT_TRUE(strcmp(dcn41_timing_r_name(DCN41_TIMING_R_COUNT), "?") == 0);
}

static void test_writeback_noop_and_ordering(struct mock_hw *hw)
{
    static uint32_t saved_regs[MOCK_MMIO_DWORDS];
    struct dcn41_dev dev;
    uint32_t seed = 0x51a7beefu;

    memset(hw, 0, sizeof(*hw));
    for (uint32_t i = 0u; i < MOCK_MMIO_DWORDS; i++) {
        hw->regs[i] = lcg_next(&seed);
    }
    memcpy(saved_regs, hw->regs, sizeof(saved_regs));

    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, hw_rreg, hw_wreg, hw_udelay,
                                 k_std_segs, 0x10000u, 0u), DCN41_OK);

    for (uint32_t pipe = 0u; pipe < DCN41_NUM_PIPES; pipe++) {
        struct dcn41_otg_timing snap1;
        struct dcn41_otg_timing snap2;
        uint32_t fw = 0u;
        uint32_t fr = 0u;
        uint32_t stride = pipe * 0x80u;
        uint32_t forbidden[10] = {
            0x34c0u + 0x1b43u + stride, /* OTG_CONTROL */
            0x34c0u + 0x1b33u + stride, /* OTG_V_TOTAL_CONTROL */
            0x34c0u + 0x1b45u + stride, /* OTG_INTERLACE_CONTROL */
            0x34c0u + 0x1b55u + stride, /* OTG_STEREO_CONTROL */
            0x34c0u + 0x1b8eu + stride, /* OTG_GLOBAL_CONTROL0 */
            0x34c0u + 0x1b89u + stride, /* OTG_MASTER_UPDATE_LOCK */
            0x34c0u + 0x1b88u + stride, /* OTG_GLOBAL_SYNC_STATUS */
            0x34c0u + 0x1b65u + stride, /* OTG_CRC_CNTL */
            0x34c0u + DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS(pipe),
            0x34c0u + DCN41_HUBPREQ_DCSURF_FLIP_CONTROL(pipe)
        };

        hw->nops = 0u;
        EXPECT_EQ_INT(dcn41_otg_read_timing(&dev, pipe, &snap1), DCN41_OK);
        EXPECT_EQ_U64(snap1.valid, 1u);
        EXPECT_EQ_U64(snap1.otg, pipe);

        hw->nops = 0u;
        EXPECT_EQ_INT(dcn41_otg_write_timing(&dev, pipe, &snap1), DCN41_OK);
        EXPECT_EQ_U64(hw->nops, DCN41_TIMING_W_COUNT);

        /* Exact 14-register write ordering and forbidden-set exclusion */
        for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_W_COUNT; i++) {
            uint32_t exp_addr = 0x34c0u + k_w_offsets[i] + stride;
            EXPECT_EQ_INT(hw->log[i].kind, 'W');
            EXPECT_EQ_U64(hw->log[i].addr, exp_addr);
            EXPECT_EQ_U64(hw->log[i].val, snap1.w[i]);
            for (uint32_t f = 0u; f < 10u; f++) {
                EXPECT_TRUE(hw->log[i].addr != forbidden[f]);
            }
        }

        /* Register file remains byte-identical and re-read diffs 0 dwords */
        EXPECT_EQ_INT(memcmp(hw->regs, saved_regs, sizeof(saved_regs)), 0);
        EXPECT_EQ_INT(dcn41_otg_read_timing(&dev, pipe, &snap2), DCN41_OK);
        EXPECT_EQ_U64(dcn41_otg_timing_diff(&snap1, &snap2, &fw, &fr), 0u);
    }
}

static void test_refusals_diff_decode_adjust(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    struct dcn41_dev uninit;
    struct dcn41_otg_timing snap0;
    struct dcn41_otg_timing zeroed;
    struct dcn41_otg_timing copy;
    struct dcn41_timing_decoded dec;
    uint32_t first_w = 0u;
    uint32_t first_r = 0u;

    memset(hw, 0, sizeof(*hw));
    memset(&uninit, 0, sizeof(uninit));
    memset(&zeroed, 0, sizeof(zeroed));

    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, hw_rreg, hw_wreg, hw_udelay,
                                 k_std_segs, 0x10000u, 0u), DCN41_OK);

    /* Seed 2560x1440@60 hardware baseline on OTG0 with upper reserved bits in V_TOTAL* */
    hw->regs[0x4feau] = 2719u;                    /* H_TOTAL */
    hw->regs[0x4fecu] = (32u << 16) | 0u;         /* H_SYNC_A */
    hw->regs[0x4febu] = (112u << 16) | 2672u;     /* H_BLANK_START_END */
    hw->regs[0x4fedu] = 0u;                       /* H_SYNC_A_CNTL */
    hw->regs[0x4fefu] = 0xa5000000u | 1480u;      /* V_TOTAL */
    hw->regs[0x4ff0u] = 0x5a000000u | 1480u;      /* V_TOTAL_MIN */
    hw->regs[0x4ff1u] = 0x3c000000u | 1480u;      /* V_TOTAL_MAX */
    hw->regs[0x4ff9u] = (5u << 16) | 0u;          /* V_SYNC_A */
    hw->regs[0x4ff8u] = (38u << 16) | 1478u;      /* V_BLANK_START_END */
    hw->regs[0x4ffau] = 0u;                       /* V_SYNC_A_CNTL */
    hw->regs[0x4feeu] = 0u;                       /* H_TIMING_CNTL */
    hw->regs[0x5045u] = 40u;                      /* VSTARTUP_PARAM */
    hw->regs[0x5046u] = (10u << 16) | 4u;         /* VUPDATE_PARAM (width=10, offset=4) */
    hw->regs[0x5047u] = 16u;                      /* VREADY_PARAM */
    hw->regs[0x5003u] = 1u;                       /* OTG_CONTROL (MASTER_EN=1) */
    hw->regs[0x5049u] = 0x1u;                     /* MASTER_UPDATE_LOCK (lock bit held) */

    EXPECT_EQ_INT(dcn41_otg_read_timing(&dev, 0u, &snap0), DCN41_OK);

    /* Pre-I/O refusals execute zero I/O */
    {
        struct dcn41_otg_timing scratch;
        hw->nops = 0u;
        EXPECT_TRUE(dcn41_otg_write_timing(&dev, 1u, &snap0) != DCN41_OK); /* pipe mismatch */
        EXPECT_TRUE(dcn41_otg_write_timing(&dev, 4u, &snap0) != DCN41_OK);
        EXPECT_TRUE(dcn41_otg_read_timing(&dev, 4u, &scratch) != DCN41_OK);
        EXPECT_TRUE(dcn41_otg_write_timing(&dev, 0u, &zeroed) != DCN41_OK);
        EXPECT_TRUE(dcn41_otg_write_timing(&dev, 0u, NULL) != DCN41_OK);
        EXPECT_TRUE(dcn41_otg_read_timing(&dev, 0u, NULL) != DCN41_OK);
        EXPECT_TRUE(dcn41_otg_write_timing(NULL, 0u, &snap0) != DCN41_OK);
        EXPECT_TRUE(dcn41_otg_write_timing(&uninit, 0u, &snap0) != DCN41_OK);
        EXPECT_TRUE(dcn41_otg_read_timing(&uninit, 0u, &scratch) != DCN41_OK);
        EXPECT_EQ_U64(hw->nops, 0u);
    }

    /* Diff indexing and NULL sentinel */
    copy = snap0;
    copy.w[DCN41_TW_V_TOTAL] ^= 1u;
    copy.r[DCN41_TR_GLOBAL_CONTROL0] ^= 1u;
    EXPECT_EQ_U64(dcn41_otg_timing_diff(&snap0, &copy, &first_w, &first_r), 2u);
    EXPECT_EQ_U64(first_w, DCN41_TW_V_TOTAL);
    EXPECT_EQ_U64(first_r, DCN41_TR_GLOBAL_CONTROL0);
    EXPECT_EQ_U64(dcn41_otg_timing_diff(NULL, &snap0, NULL, NULL), 0xffffffffu);
    EXPECT_EQ_U64(dcn41_otg_timing_diff(&snap0, NULL, NULL, NULL), 0xffffffffu);

    /* Decode 2560x1440@60 hardware baseline */
    dcn41_otg_timing_decode(&snap0, &dec);
    EXPECT_EQ_U64(dec.h_total, 2720u);
    EXPECT_EQ_U64(dec.v_total, 1481u);
    EXPECT_EQ_U64(dec.h_blank_start, 2672u);
    EXPECT_EQ_U64(dec.h_blank_end, 112u);
    EXPECT_EQ_U64(dec.v_blank_start, 1478u);
    EXPECT_EQ_U64(dec.v_blank_end, 38u);
    EXPECT_EQ_U64(dec.h_active, 2560u);
    EXPECT_EQ_U64(dec.v_active, 1440u);
    EXPECT_EQ_U64(dec.h_sync_width, 32u);
    EXPECT_EQ_U64(dec.v_sync_width, 5u);
    EXPECT_EQ_U64(dec.vstartup, 40u);
    EXPECT_EQ_U64(dec.vupdate_offset, 4u);
    EXPECT_EQ_U64(dec.vupdate_width, 10u);
    EXPECT_EQ_U64(dec.vready_offset, 16u);
    EXPECT_EQ_U64(dec.master_en, 1u);
    EXPECT_EQ_U64(dec.update_lock_held, 1u);

    /* Bounded V_TOTAL adjustment: +20 and -1 preserve active area and upper reserved bits */
    copy = snap0;
    EXPECT_EQ_INT(dcn41_otg_timing_adjust_v_total(&copy, 20), DCN41_OK);
    EXPECT_EQ_U64(copy.w[DCN41_TW_V_TOTAL], 0xa5000000u | 1500u);
    dcn41_otg_timing_decode(&copy, &dec);
    EXPECT_EQ_U64(dec.v_total, 1501u);
    EXPECT_EQ_U64(dec.v_active, 1440u);

    copy = snap0;
    EXPECT_EQ_INT(dcn41_otg_timing_adjust_v_total(&copy, -1), DCN41_OK);
    EXPECT_EQ_U64(copy.w[DCN41_TW_V_TOTAL], 0xa5000000u | 1479u);
    dcn41_otg_timing_decode(&copy, &dec);
    EXPECT_EQ_U64(dec.v_total, 1480u);
    EXPECT_EQ_U64(dec.v_active, 1440u);

    /* Refusals: 0, +/-(MAX_DELTA+1), collision with v_blank_start, invalid/NULL, 15-bit overflow */
    copy = snap0;
    EXPECT_TRUE(dcn41_otg_timing_adjust_v_total(&copy, 0) != DCN41_OK);
    EXPECT_TRUE(dcn41_otg_timing_adjust_v_total(&copy, DCN41_VTOTAL_MAX_DELTA + 1) != DCN41_OK);
    EXPECT_TRUE(dcn41_otg_timing_adjust_v_total(&copy, -(DCN41_VTOTAL_MAX_DELTA + 1)) != DCN41_OK);
    EXPECT_TRUE(dcn41_otg_timing_adjust_v_total(&copy, -2) != DCN41_OK); /* 1480 - 2 == 1478 <= v_blank_start */
    EXPECT_TRUE(dcn41_otg_timing_adjust_v_total(&zeroed, 4) != DCN41_OK);
    EXPECT_TRUE(dcn41_otg_timing_adjust_v_total(NULL, 4) != DCN41_OK);

    copy = snap0;
    copy.w[DCN41_TW_V_TOTAL] = 0x7ff0u;
    EXPECT_TRUE(dcn41_otg_timing_adjust_v_total(&copy, 32) != DCN41_OK);
}

int main(void)
{
    static struct mock_hw hw;

    test_offset_and_name_tables();
    test_writeback_noop_and_ordering(&hw);
    test_refusals_diff_decode_adjust(&hw);

    printf("test_dcn41_otg_timing: %u checks, %u failures\n", g_checks, g_failures);
    return (g_failures == 0u) ? 0 : 1;
}
