/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet contributors */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dcn41.h"
#include "dcn41_modes.h"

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
        fprintf(stderr, "FAIL %s:%d: %s == %llu (expected %llu)\n", \
                __FILE__, __LINE__, #got, \
                (unsigned long long)_got, (unsigned long long)_exp); \
    } \
} while (0)

static const struct dcn41_mode *find_mode(const char *mon, const char *label)
{
    for (size_t i = 0u; i < DCN41_MODE_COUNT; i++) {
        if (strcmp(dcn41_modes[i].monitor, mon) == 0 &&
            strcmp(dcn41_modes[i].mode, label) == 0) {
            return &dcn41_modes[i];
        }
    }
    return NULL;
}

static void check_all_rows(void)
{
    EXPECT_EQ_U64(DCN41_MODE_COUNT, 9u);

    for (size_t i = 0u; i < DCN41_MODE_COUNT; i++) {
        const struct dcn41_mode *m = &dcn41_modes[i];
        uint32_t h_sum = (uint32_t)m->h_active + m->h_front + m->h_sync + m->h_back;
        uint32_t v_sum = (uint32_t)m->v_active + m->v_front + m->v_sync + m->v_back;
        uint32_t vblank = (uint32_t)(m->v_total - m->v_active);
        uint32_t exp_vstartup = (vblank > 1u && (vblank - 1u) < 1023u) ? (vblank - 1u) : 1023u;
        uint32_t v_front_eff = (m->v_front >= 1u) ? m->v_front : 1u;
        uint32_t pclk_khz = m->pix_clk_100hz / 10u;

        EXPECT_EQ_U64(m->h_total, h_sum);
        EXPECT_EQ_U64(m->v_total, v_sum);
        EXPECT_TRUE(m->v_front >= 1u);

        EXPECT_EQ_U64(m->otg_h_total, (uint32_t)m->h_total - 1u);
        EXPECT_EQ_U64(m->otg_v_total, (uint32_t)m->v_total - 1u);
        EXPECT_EQ_U64(m->otg_h_sync_a_end, m->h_sync);
        EXPECT_EQ_U64(m->otg_v_sync_a_end, m->v_sync);
        EXPECT_EQ_U64(m->otg_h_blank_end, (uint32_t)m->h_sync + m->h_back);
        EXPECT_EQ_U64(m->otg_h_blank_start, (uint32_t)m->h_total - m->h_front);
        EXPECT_EQ_U64(m->otg_v_blank_end, (uint32_t)m->v_sync + m->v_back);
        EXPECT_EQ_U64(m->otg_v_blank_start, (uint32_t)m->v_total - v_front_eff);

        EXPECT_EQ_U64(m->otg_h_sync_a_pol, m->h_pos ? 0u : 1u);
        EXPECT_EQ_U64(m->otg_v_sync_a_pol, m->v_pos ? 0u : 1u);

        EXPECT_EQ_U64(dcn41_nominal_refresh_mhz(m->pix_clk_100hz, m->h_total, m->v_total),
                      m->refresh_mhz);
        EXPECT_EQ_U64(m->max_vstartup, exp_vstartup);

        if (m->signal == DCN41_MODE_SIGNAL_DP) {
            EXPECT_EQ_U64(m->otg_start_point, 1u);
            EXPECT_EQ_U64(m->tmds_pixel_rate_div, 1u);
            EXPECT_EQ_U64(m->req_kbps_8, (uint64_t)pclk_khz * 24ULL);
            EXPECT_EQ_U64(m->req_kbps_10, (uint64_t)pclk_khz * 30ULL);
            EXPECT_TRUE(m->link_kbps_8 >= m->req_kbps_8);
            EXPECT_TRUE(m->link_kbps_10 >= m->req_kbps_10);
            EXPECT_TRUE(m->dp_lanes_8 == 1u || m->dp_lanes_8 == 2u || m->dp_lanes_8 == 4u);
            EXPECT_TRUE(m->dp_lanes_10 == 1u || m->dp_lanes_10 == 2u || m->dp_lanes_10 == 4u);
            EXPECT_EQ_U64(m->hdmi_tmds_khz_8, 0u);
            EXPECT_EQ_U64(m->hdmi_tmds_khz_10, 0u);
        } else {
            uint32_t tmds_8 = pclk_khz;
            uint32_t tmds_10 = (uint32_t)(((uint64_t)pclk_khz * 5ULL) / 4ULL);

            EXPECT_EQ_U64(m->signal, DCN41_MODE_SIGNAL_HDMI);
            EXPECT_EQ_U64(m->otg_start_point, 0u);
            EXPECT_EQ_U64(m->tmds_pixel_rate_div, 4u);
            EXPECT_EQ_U64(m->hdmi_tmds_khz_8, tmds_8);
            EXPECT_EQ_U64(m->hdmi_tmds_khz_10, tmds_10);
            EXPECT_EQ_U64(m->hdmi_scramble_8, (tmds_8 > 340000u) ? 1u : 0u);
            EXPECT_EQ_U64(m->hdmi_scramble_10, (tmds_10 > 340000u) ? 1u : 0u);
            EXPECT_EQ_U64(m->hdmi_within_dio_8, (tmds_8 <= 600000u) ? 1u : 0u);
            EXPECT_EQ_U64(m->hdmi_within_dio_10, (tmds_10 <= 600000u) ? 1u : 0u);
            EXPECT_EQ_U64(m->link_kbps_8, 0u);
            EXPECT_EQ_U64(m->link_kbps_10, 0u);
        }
    }
}

static void check_reference_rows(void)
{
    const struct dcn41_mode *m;

    /* CEA 1080p60 HDMI */
    m = find_mode("SINK-B", "1920x1080@60");
    EXPECT_TRUE(m != NULL);
    if (m != NULL) {
        EXPECT_EQ_U64(m->signal, DCN41_MODE_SIGNAL_HDMI);
        EXPECT_EQ_U64(m->pix_clk_100hz, 1485000u);
        EXPECT_EQ_U64(m->refresh_mhz, 60000u);
        EXPECT_EQ_U64(m->h_total, 2200u);
        EXPECT_EQ_U64(m->v_total, 1125u);
        EXPECT_EQ_U64(m->otg_h_blank_start, 2112u);
        EXPECT_EQ_U64(m->otg_h_blank_end, 192u);
        EXPECT_EQ_U64(m->otg_v_blank_start, 1121u);
        EXPECT_EQ_U64(m->otg_v_blank_end, 41u);
        EXPECT_EQ_U64(m->hdmi_tmds_khz_8, 148500u);
        EXPECT_EQ_U64(m->hdmi_scramble_8, 0u);
        EXPECT_EQ_U64(m->hdmi_within_dio_8, 1u);
    }

    /* 1440p165 DP */
    m = find_mode("SINK-A", "2560x1440@165");
    EXPECT_TRUE(m != NULL);
    if (m != NULL) {
        EXPECT_EQ_U64(m->signal, DCN41_MODE_SIGNAL_DP);
        EXPECT_EQ_U64(m->pix_clk_100hz, 6466400u);
        EXPECT_EQ_U64(m->refresh_mhz, 165000u);
        EXPECT_EQ_U64(m->h_total, 2666u);
        EXPECT_EQ_U64(m->v_total, 1470u);
        EXPECT_EQ_U64(m->dp_lanes_8, 4u);
        EXPECT_EQ_U64(m->dp_rate_code_8, 0x14u);
        EXPECT_EQ_U64(m->dp_rate_code_10, 0x1eu);
        EXPECT_EQ_U64(m->max_vstartup, 29u);
    }

    /* 4K60 HDMI */
    m = find_mode("SINK-C", "3840x2160@60");
    EXPECT_TRUE(m != NULL);
    if (m != NULL) {
        EXPECT_EQ_U64(m->signal, DCN41_MODE_SIGNAL_HDMI);
        EXPECT_EQ_U64(m->pix_clk_100hz, 5940000u);
        EXPECT_EQ_U64(m->refresh_mhz, 60000u);
        EXPECT_EQ_U64(m->h_total, 4400u);
        EXPECT_EQ_U64(m->v_total, 2250u);
        EXPECT_EQ_U64(m->hdmi_tmds_khz_8, 594000u);
        EXPECT_EQ_U64(m->hdmi_tmds_khz_10, 742500u);
        EXPECT_EQ_U64(m->hdmi_scramble_8, 1u);
        EXPECT_EQ_U64(m->hdmi_within_dio_8, 1u);
        EXPECT_EQ_U64(m->hdmi_within_dio_10, 0u);
    }
}

int main(void)
{
    check_all_rows();
    check_reference_rows();

    printf("test_dcn41_modes: %u checks, %u failures\n", g_checks, g_failures);
    return (g_failures == 0u) ? 0 : 1;
}
