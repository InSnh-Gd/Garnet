/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_psp_smu.c: PSP v14.0.x & SMU 14.0.x implementation.
 */
#include "rdna4_psp_smu.h"

#include <string.h>

static inline uint16_t rd_le16(const uint8_t *p, size_t off) {
    return (uint16_t)p[off] | ((uint16_t)p[off + 1u] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p, size_t off) {
    return (uint32_t)rd_le16(p, off) | ((uint32_t)rd_le16(p, off + 2u) << 16);
}

static inline void wr_le16(uint8_t *p, size_t off, uint16_t v) {
    p[off]     = (uint8_t)(v & 0xFFu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_le32(uint8_t *p, size_t off, uint32_t v) {
    wr_le16(p, off, (uint16_t)(v & 0xFFFFu));
    wr_le16(p, off + 2u, (uint16_t)((v >> 16) & 0xFFFFu));
}

static bool mc_to_vram_off(const rdna4_pci_rom_state_t *pci, uint64_t mc_addr, uint64_t *out_off) {
    if (!pci || !out_off) return false;
    if (mc_addr < pci->vram_mc_base) return false;
    const uint64_t off = mc_addr - pci->vram_mc_base;
    if (off >= pci->vram_total_bytes) return false;
    *out_off = off;
    return true;
}

static void init_default_od(rdna4_smu_od_state_t *od) {
    memset(od, 0, sizeof(*od));
    od->feature_ctrl_mask = (1u << RDNA4_OD_FEAT_PPT_BIT) |
                            (1u << RDNA4_OD_FEAT_FAN_CURVE_BIT) |
                            (1u << RDNA4_OD_FEAT_ZERO_FAN_BIT);
    od->ppt_offset_pct = 0;
    od->fan_temp_pts[0] = 35u; od->fan_pwm_pts[0] = 25u;
    od->fan_temp_pts[1] = 50u; od->fan_pwm_pts[1] = 40u;
    od->fan_temp_pts[2] = 65u; od->fan_pwm_pts[2] = 58u;
    od->fan_temp_pts[3] = 80u; od->fan_pwm_pts[3] = 78u;
    od->fan_temp_pts[4] = 95u; od->fan_pwm_pts[4] = 100u;
    od->fan_min_pwm = 20u;
    od->fan_zero_rpm_enable = 1u;
    od->fan_mode = 0u; /* Auto */
    od->max_op_temp = 105u;
}

static const uint32_t g_dpm_tables[RDNA4_PPCLK_COUNT][4] = {
    [RDNA4_PPCLK_GFXCLK] = { 500u, 1400u, 2200u, 2970u },
    [RDNA4_PPCLK_SOCCLK] = { 400u,  800u, 1100u, 1200u },
    [RDNA4_PPCLK_UCLK]   = {  96u,  675u, 1000u, 1250u },
    [RDNA4_PPCLK_FCLK]   = { 400u,  900u, 1500u, 1800u },
    [RDNA4_PPCLK_DCLK_0] = { 400u,  800u, 1200u, 1600u },
    [RDNA4_PPCLK_VCLK_0] = { 400u,  900u, 1400u, 1800u },
    [6]                  = { 400u,  800u, 1200u, 1600u },
    [7]                  = { 400u,  900u, 1400u, 1800u },
};

void rdna4_psp_smu_init(rdna4_psp_smu_ctx_t *ctx,
                        const rdna4_sku_profile_t *sku,
                        rdna4_pci_rom_state_t *pci,
                        rdna4_trap_log_t *traps) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->sku = sku;
    ctx->pci = pci;
    ctx->traps = traps;
    rdna4_psp_smu_reset(ctx);
}

void rdna4_psp_smu_reset(rdna4_psp_smu_ctx_t *ctx) {
    if (!ctx || !ctx->sku) return;
    memset(&ctx->psp, 0, sizeof(ctx->psp));
    memset(&ctx->smu, 0, sizeof(ctx->smu));

    /* Power-on reset state: IFWI ready, bootloader awaiting commands */
    ctx->psp.ifwi_ready = true;
    ctx->psp.bl_status = 0x80000000u; /* kPSPBootloaderReadyBit */
    ctx->psp.sos_version = ctx->sku->is_navi48 ? 0x003A0E20u : 0x003B0E15u;
    ctx->psp.sos_alive = false;

    /* SMU 14.0.x comes online after IFWI init */
    ctx->smu.online = true;
    ctx->smu.smu_version = ((uint32_t)ctx->sku->mp1_major << 16) |
                           ((uint32_t)ctx->sku->mp1_minor << 8) |
                           ctx->sku->mp1_rev;
    ctx->smu.driver_if_version = ctx->sku->smu_driver_if_ver;
    ctx->smu.c2pmsg_90 = RDNA4_SMU_RESP_OK;
    ctx->smu.c2pmsg_54 = RDNA4_SMU_RESP_OK;
    ctx->smu.temp_edge_c = 42u;
    ctx->smu.fan_rpm = 1200u;
    ctx->smu.golden_tsc = 0x0000001000000000ULL;

    for (uint32_t c = 0u; c < RDNA4_PPCLK_COUNT; ++c) {
        ctx->smu.hard_min_mhz[c] = g_dpm_tables[c][0];
        ctx->smu.hard_max_mhz[c] = g_dpm_tables[c][3];
        ctx->smu.soft_min_mhz[c] = g_dpm_tables[c][0];
        ctx->smu.soft_max_mhz[c] = g_dpm_tables[c][3];
        ctx->smu.curr_clk_mhz[c] = g_dpm_tables[c][1];
    }
    ctx->smu.uclk_pinned = false;
    init_default_od(&ctx->smu.od);
}

/* ---- PSP GPCOM Ring Command Processor ---- */
static void psp_process_gpcom_ring(rdna4_psp_smu_ctx_t *ctx) {
    rdna4_psp_state_t *p = &ctx->psp;
    if (!p->ring_created || p->ring_size < 64u || !ctx->pci) return;

    const uint32_t num_frames = p->ring_size / 64u;
    uint32_t safety = 0u;
    while (p->ring_rptr != p->ring_wptr && safety < 64u) {
        safety++;
        const uint32_t slot = p->ring_rptr % num_frames;
        uint64_t ring_vram_off = 0u;
        uint8_t frame[64];
        if (!mc_to_vram_off(ctx->pci, p->ring_base_mc + (uint64_t)slot * 64u, &ring_vram_off) ||
            !rdna4_vram_read(ctx->pci, ring_vram_off, frame, sizeof(frame))) {
            p->last_resp_status = 0xFFFF0001u;
            break;
        }

        const uint64_t cmd_mc = (uint64_t)rd_le32(frame, 0u) |
                                ((uint64_t)rd_le32(frame, 4u) << 32);
        const uint64_t fence_mc = (uint64_t)rd_le32(frame, 12u) |
                                  ((uint64_t)rd_le32(frame, 16u) << 32);
        const uint32_t fence_val = rd_le32(frame, 20u);

        uint64_t cmd_vram_off = 0u;
        uint8_t cmd_buf[128];
        memset(cmd_buf, 0, sizeof(cmd_buf));
        uint32_t resp_status = 0u;

        if (mc_to_vram_off(ctx->pci, cmd_mc, &cmd_vram_off) &&
            rdna4_vram_read(ctx->pci, cmd_vram_off, cmd_buf, sizeof(cmd_buf))) {
            const uint32_t cmd_id = rd_le32(cmd_buf, 8u);
            const uint32_t resp_off = rd_le32(cmd_buf, 20u);

            switch (cmd_id) {
                case 5u: /* SETUP_TMR */
                    p->tmr_mc_addr = (uint64_t)rd_le32(cmd_buf, 28u) |
                                     ((uint64_t)rd_le32(cmd_buf, 32u) << 32);
                    p->tmr_size = rd_le32(cmd_buf, 36u);
                    p->tmr_ready = (p->tmr_size > 0u);
                    break;
                case 6u: { /* LOAD_IP_FW */
                    const uint32_t fw_type = rd_le32(cmd_buf, 40u);
                    if (fw_type < 64u) {
                        p->fw_loaded_mask_lo |= (1ULL << fw_type);
                    } else if (fw_type < 128u) {
                        p->fw_loaded_mask_hi |= (1ULL << (fw_type - 64u));
                    }
                    break;
                }
                case 0x20u: /* LOAD_TOC */
                    p->toc_loaded = true;
                    break;
                case 0x21u: /* AUTOLOAD_RLC */
                    p->rlc_autoloaded = true;
                    break;
                case 0x50u: /* FB_FW_RESERV_ADDR */
                case 0x51u: /* FB_FW_RESERV_EXT_ADDR */
                    break;
                default:
                    resp_status = 0u;
                    break;
            }

            /* Write response status = 0 at cmd_mc + resp_off */
            if (resp_off < 1024u) {
                uint8_t resp_bytes[16];
                memset(resp_bytes, 0, sizeof(resp_bytes));
                wr_le32(resp_bytes, 0u, resp_status);
                (void)rdna4_vram_write(ctx->pci, cmd_vram_off + resp_off, resp_bytes, sizeof(resp_bytes));
            }
        } else {
            resp_status = 0xFFFF0002u;
        }

        /* Write fence completion value */
        uint64_t fence_vram_off = 0u;
        if (fence_mc != 0u && mc_to_vram_off(ctx->pci, fence_mc, &fence_vram_off)) {
            uint8_t fbuf[4];
            wr_le32(fbuf, 0u, fence_val);
            (void)rdna4_vram_write(ctx->pci, fence_vram_off, fbuf, sizeof(fbuf));
        }

        p->last_resp_status = resp_status;
        p->cmds_processed++;
        p->ring_rptr = (p->ring_rptr + 1u) % num_frames;
    }
}

/* ---- SMU Table Builders & Validators ---- */
static void smu_write_metrics_table(rdna4_psp_smu_ctx_t *ctx) {
    uint64_t vram_off = 0u;
    if (!mc_to_vram_off(ctx->pci, ctx->smu.driver_dram_mc, &vram_off)) return;

    /* 260-byte SmuMetrics matching amdgpu_smu.h */
    uint8_t m[260];
    memset(m, 0, sizeof(m));
    ctx->smu.metrics_counter++;

    /* CurrClock[0..10] at offset 0 (44 bytes) */
    for (uint32_t i = 0u; i < RDNA4_PPCLK_COUNT; ++i) {
        wr_le32(m, i * 4u, ctx->smu.curr_clk_mhz[i]);
    }
    wr_le32(m, 6u * 4u, 1150u); /* DISPCLK */
    wr_le32(m, 7u * 4u, 1150u); /* DPPCLK */

    /* AverageGfxclkFrequencyTarget / PreDs / PostDs at offset 44 */
    wr_le16(m, 44u, (uint16_t)ctx->smu.curr_clk_mhz[RDNA4_PPCLK_GFXCLK]);
    wr_le16(m, 46u, (uint16_t)ctx->smu.curr_clk_mhz[RDNA4_PPCLK_GFXCLK]);
    wr_le16(m, 48u, (uint16_t)ctx->smu.curr_clk_mhz[RDNA4_PPCLK_GFXCLK]);
    wr_le16(m, 68u, (uint16_t)ctx->sku->default_ppt_watts); /* dGPU_W_MAX */

    /* MetricsCounter at offset 104 */
    wr_le32(m, 104u, ctx->smu.metrics_counter);

    /* AverageGfxActivity / UclkActivity at offset 124 */
    wr_le16(m, 124u, ctx->smu.gfxoff_entered ? 0u : 25u);
    wr_le16(m, 126u, ctx->smu.uclk_pinned ? 60u : 15u);

    /* AverageSocketPower / TotalBoardPower at offset 136 */
    const uint16_t pwr = ctx->smu.gfxoff_entered ? 12u : 68u;
    wr_le16(m, 136u, pwr);
    wr_le16(m, 138u, (uint16_t)(pwr + 8u));

    /* AvgTemperature[EDGE=0, HOTSPOT=1] at offset 140 */
    wr_le16(m, 140u, (uint16_t)ctx->smu.temp_edge_c);
    wr_le16(m, 142u, (uint16_t)(ctx->smu.temp_edge_c + 12u));

    /* PcieRate, PcieWidth, AvgFanPwm, Padding, AvgFanRpm at offset 166 */
    m[166u] = 4u;  /* Gen4 */
    m[167u] = 16u; /* x16 */
    m[168u] = 40u; /* 40% PWM */
    wr_le16(m, 170u, (uint16_t)ctx->smu.fan_rpm);

    (void)rdna4_vram_write(ctx->pci, vram_off, m, sizeof(m));
}

static void smu_write_od_table(rdna4_psp_smu_ctx_t *ctx) {
    uint64_t vram_off = 0u;
    if (!mc_to_vram_off(ctx->pci, ctx->smu.driver_dram_mc, &vram_off)) return;

    /* 156-byte OverDriveTable_t matching smu14_od_pure.h offsets */
    uint8_t od[RDNA4_OD_TABLE_BYTES];
    memset(od, 0, sizeof(od));
    wr_le32(od, 0u, ctx->smu.od.feature_ctrl_mask);
    wr_le16(od, 36u, (uint16_t)ctx->smu.od.ppt_offset_pct);
    for (uint32_t i = 0u; i < RDNA4_OD_FAN_CURVE_POINTS; ++i) {
        od[40u + i] = ctx->smu.od.fan_pwm_pts[i];
        od[46u + i] = ctx->smu.od.fan_temp_pts[i];
    }
    wr_le16(od, 52u, ctx->smu.od.fan_min_pwm);
    od[60u] = ctx->smu.od.fan_zero_rpm_enable;
    od[62u] = ctx->smu.od.fan_mode;
    od[63u] = ctx->smu.od.max_op_temp;

    (void)rdna4_vram_write(ctx->pci, vram_off, od, sizeof(od));
}

/* Strict OverDrive 5-point fan curve & PPT power-cap bounds validation */
static bool smu_validate_and_apply_od_table(rdna4_psp_smu_ctx_t *ctx) {
    uint64_t vram_off = 0u;
    if (!mc_to_vram_off(ctx->pci, ctx->smu.driver_dram_mc, &vram_off)) {
        ctx->smu.od.reject_count++;
        return false;
    }

    uint8_t raw[RDNA4_OD_TABLE_BYTES];
    if (!rdna4_vram_read(ctx->pci, vram_off, raw, sizeof(raw))) {
        ctx->smu.od.reject_count++;
        return false;
    }

    const uint32_t feat_mask = rd_le32(raw, 0u);
    const int16_t ppt_pct = (int16_t)rd_le16(raw, 36u);
    const uint16_t fan_min_pwm = rd_le16(raw, 52u);
    const uint8_t fan_zero_rpm = raw[60u];
    const uint8_t fan_mode = raw[62u];
    const uint8_t max_op_temp = raw[63u];

    /* 1. Validate PPT power-cap percentage bounds against SKU limits */
    if ((feat_mask & (1u << RDNA4_OD_FEAT_PPT_BIT)) != 0u) {
        if (ppt_pct < ctx->sku->od_ppt_min_pct || ppt_pct > ctx->sku->od_ppt_max_pct) {
            ctx->smu.od.reject_count++;
            return false;
        }
    }

    /* 2. Validate 5-point fan curve bounds and monotonicity */
    if ((feat_mask & (1u << RDNA4_OD_FEAT_FAN_CURVE_BIT)) != 0u) {
        if (fan_mode > 1u || fan_min_pwm > 100u) {
            ctx->smu.od.reject_count++;
            return false;
        }
        const uint8_t temp_ceiling = (max_op_temp >= 60u && max_op_temp <= 115u) ? max_op_temp : 105u;
        for (uint32_t i = 0u; i < RDNA4_OD_FAN_CURVE_POINTS; ++i) {
            const uint8_t pwm = raw[40u + i];
            const uint8_t temp = raw[46u + i];
            if (pwm < fan_min_pwm || pwm > 100u) {
                ctx->smu.od.reject_count++;
                return false;
            }
            if (temp < 25u || temp > temp_ceiling) {
                ctx->smu.od.reject_count++;
                return false;
            }
            if (i > 0u) {
                if (temp <= raw[46u + i - 1u]) { /* strictly increasing temperature points */
                    ctx->smu.od.reject_count++;
                    return false;
                }
                if (pwm < raw[40u + i - 1u]) {   /* non-decreasing PWM curve */
                    ctx->smu.od.reject_count++;
                    return false;
                }
            }
        }
    }

    /* Commit validated OverDrive table */
    ctx->smu.od.feature_ctrl_mask = feat_mask;
    if ((feat_mask & (1u << RDNA4_OD_FEAT_PPT_BIT)) != 0u) {
        ctx->smu.od.ppt_offset_pct = ppt_pct;
    }
    if ((feat_mask & (1u << RDNA4_OD_FEAT_FAN_CURVE_BIT)) != 0u) {
        for (uint32_t i = 0u; i < RDNA4_OD_FAN_CURVE_POINTS; ++i) {
            ctx->smu.od.fan_pwm_pts[i] = raw[40u + i];
            ctx->smu.od.fan_temp_pts[i] = raw[46u + i];
        }
        ctx->smu.od.fan_min_pwm = fan_min_pwm;
        ctx->smu.od.fan_mode = fan_mode;
    }
    if ((feat_mask & (1u << RDNA4_OD_FEAT_ZERO_FAN_BIT)) != 0u) {
        ctx->smu.od.fan_zero_rpm_enable = fan_zero_rpm ? 1u : 0u;
    }
    if (max_op_temp >= 60u && max_op_temp <= 115u) {
        ctx->smu.od.max_op_temp = max_op_temp;
    }
    ctx->smu.od.apply_count++;
    return true;
}

static void smu_update_effective_clk(rdna4_smu_state_t *s, uint32_t clk) {
    if (clk >= RDNA4_PPCLK_COUNT) return;
    uint32_t lo = s->hard_min_mhz[clk];
    if (s->soft_min_mhz[clk] > lo) lo = s->soft_min_mhz[clk];
    uint32_t hi = s->hard_max_mhz[clk];
    if (s->soft_max_mhz[clk] < hi) hi = s->soft_max_mhz[clk];
    if (lo > hi) lo = hi;
    s->curr_clk_mhz[clk] = lo;
    if (clk == RDNA4_PPCLK_UCLK) {
        s->uclk_pinned = (s->hard_min_mhz[RDNA4_PPCLK_UCLK] >= g_dpm_tables[RDNA4_PPCLK_UCLK][2]);
    }
}

static void smu_execute_ppsmc(rdna4_psp_smu_ctx_t *ctx, uint32_t msg) {
    rdna4_smu_state_t *s = &ctx->smu;
    const uint32_t param = s->c2pmsg_82;
    s->c2pmsg_66 = msg;

    if (!s->online) {
        s->c2pmsg_90 = RDNA4_SMU_RESP_REJECTED_PREREQ;
        return;
    }

    switch (msg) {
        case RDNA4_PPSMC_TEST_MESSAGE:
            s->c2pmsg_82 = param + 1u;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_GET_SMU_VERSION:
            s->c2pmsg_82 = s->smu_version;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_GET_DRIVER_IF_VERSION:
            s->c2pmsg_82 = s->driver_if_version;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_SET_ALLOWED_FEAT_LO:
            s->allowed_feat_lo = param;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_SET_ALLOWED_FEAT_HI:
            s->allowed_feat_hi = param;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_ENABLE_ALL_FEATURES:
            s->running_feat_lo = s->allowed_feat_lo ? s->allowed_feat_lo : 0xFFFFFFFFu;
            s->running_feat_hi = s->allowed_feat_hi ? s->allowed_feat_hi : 0x0000FFFFu;
            s->dpm_enabled = true;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_DISABLE_ALL_FEATURES:
            s->running_feat_lo = 0u;
            s->running_feat_hi = 0u;
            s->dpm_enabled = false;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_GET_RUNNING_FEAT_LO:
            s->c2pmsg_82 = s->running_feat_lo;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_GET_RUNNING_FEAT_HI:
            s->c2pmsg_82 = s->running_feat_hi;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_SET_DRIVER_DRAM_HI:
            s->driver_dram_mc = (s->driver_dram_mc & 0x00000000FFFFFFFFULL) |
                                ((uint64_t)param << 32);
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_SET_DRIVER_DRAM_LO:
            s->driver_dram_mc = (s->driver_dram_mc & 0xFFFFFFFF00000000ULL) |
                                (uint64_t)param;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_TRANSFER_SMU2DRAM:
            if (param == RDNA4_SMU_TABLE_METRICS) {
                smu_write_metrics_table(ctx);
                s->c2pmsg_82 = 0u;
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else if (param == RDNA4_SMU_TABLE_OVERDRIVE) {
                smu_write_od_table(ctx);
                s->c2pmsg_82 = 0u;
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                s->c2pmsg_82 = 0u;
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            }
            break;
        case RDNA4_PPSMC_TRANSFER_DRAM2SMU:
            if (param == RDNA4_SMU_TABLE_OVERDRIVE) {
                if (smu_validate_and_apply_od_table(ctx)) {
                    s->c2pmsg_82 = 0x00u; /* kTableTransferOk */
                    s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
                } else {
                    s->c2pmsg_82 = 0xFFu; /* kTableTransferFailed */
                    s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
                }
            } else {
                s->c2pmsg_82 = 0x00u;
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            }
            break;
        case RDNA4_PPSMC_USE_DEFAULT_PPTABLE:
            init_default_od(&s->od);
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_SET_HARD_MIN_BY_FREQ: {
            const uint32_t clk = (param >> 16) & 0xFFu;
            const uint32_t mhz = param & 0xFFFFu;
            if (clk < RDNA4_PPCLK_COUNT) {
                s->hard_min_mhz[clk] = mhz;
                smu_update_effective_clk(s, clk);
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
            }
            break;
        }
        case RDNA4_PPSMC_SET_HARD_MAX_BY_FREQ: {
            const uint32_t clk = (param >> 16) & 0xFFu;
            const uint32_t mhz = param & 0xFFFFu;
            if (clk < RDNA4_PPCLK_COUNT) {
                s->hard_max_mhz[clk] = mhz;
                smu_update_effective_clk(s, clk);
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
            }
            break;
        }
        case RDNA4_PPSMC_SET_SOFT_MIN_BY_FREQ: {
            const uint32_t clk = (param >> 16) & 0xFFu;
            const uint32_t mhz = param & 0xFFFFu;
            if (clk < RDNA4_PPCLK_COUNT) {
                s->soft_min_mhz[clk] = mhz;
                smu_update_effective_clk(s, clk);
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
            }
            break;
        }
        case RDNA4_PPSMC_SET_SOFT_MAX_BY_FREQ: {
            const uint32_t clk = (param >> 16) & 0xFFu;
            const uint32_t mhz = param & 0xFFFFu;
            if (clk < RDNA4_PPCLK_COUNT) {
                s->soft_max_mhz[clk] = mhz;
                smu_update_effective_clk(s, clk);
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
            }
            break;
        }
        case RDNA4_PPSMC_GET_MIN_DPM_FREQ: {
            const uint32_t clk = param & 0xFFu;
            if (clk < RDNA4_PPCLK_COUNT) {
                s->c2pmsg_82 = g_dpm_tables[clk][0];
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
            }
            break;
        }
        case RDNA4_PPSMC_GET_MAX_DPM_FREQ: {
            const uint32_t clk = param & 0xFFu;
            if (clk < RDNA4_PPCLK_COUNT) {
                s->c2pmsg_82 = g_dpm_tables[clk][3];
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
            }
            break;
        }
        case RDNA4_PPSMC_GET_DPM_FREQ_BY_INDEX: {
            const uint32_t clk = (param >> 16) & 0xFFu;
            const uint32_t idx = param & 0xFFu;
            if (clk >= RDNA4_PPCLK_COUNT) {
                s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
            } else if (idx == 0xFFu) {
                s->c2pmsg_82 = 4u; /* 4 discrete DPM levels */
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else if (idx < 4u) {
                s->c2pmsg_82 = g_dpm_tables[clk][idx];
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                s->c2pmsg_90 = RDNA4_SMU_RESP_FAILED;
            }
            break;
        }
        case RDNA4_PPSMC_ALLOW_GFXOFF:
            s->gfxoff_allowed = true;
            s->gfxoff_entered = true;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_DISALLOW_GFXOFF:
            s->gfxoff_allowed = false;
            s->gfxoff_entered = false;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_BACO_AUDIO_D3_PME:
            s->audio_d3_pme_armed = true;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_ARM_D3:
            if (param == RDNA4_D3HOT_SEQ_ULPS) {
                s->baco_entered = false;
                s->d3_armed = false;
                s->audio_d3_pme_armed = false;
                s->d3_seq = param;
                s->baco_exit_count++;
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            } else {
                if (ctx->baco_precond_fn &&
                    !ctx->baco_precond_fn(ctx->baco_precond_ctx, msg, param)) {
                    s->baco_reject_count++;
                    s->c2pmsg_90 = RDNA4_SMU_RESP_REJECTED_PREREQ;
                    break;
                }
                s->d3_armed = true;
                s->baco_entered = true;
                s->d3_seq = param;
                s->baco_enter_count++;
                s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            }
            break;
        case RDNA4_PPSMC_ENTER_BACO:
            if (ctx->baco_precond_fn &&
                !ctx->baco_precond_fn(ctx->baco_precond_ctx, msg, param)) {
                s->baco_reject_count++;
                s->c2pmsg_90 = RDNA4_SMU_RESP_REJECTED_PREREQ;
                break;
            }
            s->baco_entered = true;
            s->d3_seq = param;
            s->baco_enter_count++;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_EXIT_BACO:
            s->baco_entered = false;
            s->d3_armed = false;
            s->audio_d3_pme_armed = false;
            s->baco_exit_count++;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_POWER_UP_VCN:
            s->vcn_powered = true;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_POWER_DOWN_VCN:
            s->vcn_powered = false;
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        case RDNA4_PPSMC_SET_WORKLOAD_MASK:
        case RDNA4_PPSMC_PREPARE_MP1_FOR_UNLOAD:
            s->c2pmsg_90 = RDNA4_SMU_RESP_OK;
            break;
        default:
            s->c2pmsg_90 = RDNA4_SMU_RESP_UNKNOWN_CMD;
            break;
    }
}

bool rdna4_psp_smu_mmio_read(rdna4_psp_smu_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val) {
    if (!ctx || !out_val) return false;

    /* MP0 / PSP block */
    if (reg_dw >= RDNA4_MP0_BASE && reg_dw < RDNA4_MP0_BASE + 0x200u) {
        const uint32_t off = reg_dw - RDNA4_MP0_BASE;
        switch (off) {
            case RDNA4_MP0_C2PMSG_33:
                *out_val = ctx->psp.ifwi_ready ? 0x80000000u : 0u;
                return true;
            case RDNA4_MP0_C2PMSG_35:
                *out_val = ctx->psp.bl_status;
                return true;
            case RDNA4_MP0_C2PMSG_36:
                *out_val = ctx->psp.bl_cmd;
                return true;
            case RDNA4_MP0_C2PMSG_64:
                *out_val = 0x80000000u; /* Ring control ready */
                return true;
            case RDNA4_MP0_C2PMSG_67:
                *out_val = ctx->psp.ring_wptr;
                return true;
            case RDNA4_MP0_C2PMSG_69:
            case RDNA4_MP0_C2PMSG_101:
                *out_val = (uint32_t)(ctx->psp.ring_base_mc & 0xFFFFFFFFu);
                return true;
            case RDNA4_MP0_C2PMSG_70:
            case RDNA4_MP0_C2PMSG_102:
                *out_val = (uint32_t)(ctx->psp.ring_base_mc >> 32);
                return true;
            case RDNA4_MP0_C2PMSG_71:
            case RDNA4_MP0_C2PMSG_103:
                *out_val = ctx->psp.ring_size;
                return true;
            case RDNA4_MP0_C2PMSG_81:
                *out_val = ctx->psp.sos_alive ? ctx->psp.sos_version : 0u;
                return true;
            default:
                *out_val = 0u;
                return true;
        }
    }

    /* MP1 / SMU block */
    if (reg_dw >= RDNA4_MP1_SEG1_BASE && reg_dw < RDNA4_MP1_SEG1_BASE + 0x200u) {
        const uint32_t off = reg_dw - RDNA4_MP1_SEG1_BASE;
        switch (off) {
            case RDNA4_MP1_C2PMSG_53: *out_val = ctx->smu.c2pmsg_53; return true;
            case RDNA4_MP1_C2PMSG_54: *out_val = ctx->smu.c2pmsg_54; return true;
            case RDNA4_MP1_C2PMSG_66: *out_val = ctx->smu.c2pmsg_66; return true;
            case RDNA4_MP1_C2PMSG_75: *out_val = ctx->smu.c2pmsg_75; return true;
            case RDNA4_MP1_C2PMSG_82: *out_val = ctx->smu.c2pmsg_82; return true;
            case RDNA4_MP1_C2PMSG_90: *out_val = ctx->smu.c2pmsg_90; return true;
            default:
                *out_val = 0u;
                return true;
        }
    }

    /* THM block */
    if (reg_dw >= RDNA4_THM_BASE && reg_dw < RDNA4_THM_BASE + 0x40u) {
        const uint32_t off = reg_dw - RDNA4_THM_BASE;
        if (off == 0x00u) { /* TCON_CUR_TMP: bits [31:21] = degC * 8 */
            *out_val = (ctx->smu.temp_edge_c * 8u) << 21;
            return true;
        }
        if (off == 0x15u) { /* CG_TACH_STATUS */
            *out_val = ctx->smu.fan_rpm;
            return true;
        }
        *out_val = 0u;
        return true;
    }

    /* SMUIO Golden TSC */
    if (reg_dw >= RDNA4_SMUIO_SEG1_BASE && reg_dw < RDNA4_SMUIO_SEG1_BASE + 0x40u) {
        const uint32_t off = reg_dw - RDNA4_SMUIO_SEG1_BASE;
        ctx->smu.golden_tsc += 1000u;
        if (off == 0x2Du) {
            *out_val = (uint32_t)(ctx->smu.golden_tsc >> 32);
            return true;
        }
        if (off == 0x2Eu) {
            *out_val = (uint32_t)(ctx->smu.golden_tsc & 0xFFFFFFFFu);
            return true;
        }
        *out_val = 0u;
        return true;
    }

    return false;
}

bool rdna4_psp_smu_mmio_write(rdna4_psp_smu_ctx_t *ctx, uint32_t reg_dw, uint32_t val) {
    if (!ctx) return false;

    /* MP0 / PSP block */
    if (reg_dw >= RDNA4_MP0_BASE && reg_dw < RDNA4_MP0_BASE + 0x200u) {
        const uint32_t off = reg_dw - RDNA4_MP0_BASE;
        switch (off) {
            case RDNA4_MP0_C2PMSG_35:
                ctx->psp.bl_cmd = val;
                /* LoadSOSDrv (0x20000) brings SOS alive */
                if ((val & 0x000F0000u) == 0x00020000u) {
                    ctx->psp.sos_alive = true;
                }
                ctx->psp.bl_status = 0x80000000u; /* Command complete, status=0 */
                return true;
            case RDNA4_MP0_C2PMSG_36:
                return true;
            case RDNA4_MP0_C2PMSG_64:
                if (val == 0x00010000u || val == 0x00020000u) {
                    ctx->psp.ring_created = true;
                    ctx->psp.ring_rptr = 0u;
                    ctx->psp.ring_wptr = 0u;
                } else if (val == 0x00030000u) {
                    ctx->psp.ring_created = false;
                }
                return true;
            case RDNA4_MP0_C2PMSG_67:
                ctx->psp.ring_wptr = val;
                psp_process_gpcom_ring(ctx);
                return true;
            case RDNA4_MP0_C2PMSG_69:
            case RDNA4_MP0_C2PMSG_101:
                ctx->psp.ring_base_mc = (ctx->psp.ring_base_mc & 0xFFFFFFFF00000000ULL) | val;
                return true;
            case RDNA4_MP0_C2PMSG_70:
            case RDNA4_MP0_C2PMSG_102:
                ctx->psp.ring_base_mc = (ctx->psp.ring_base_mc & 0x00000000FFFFFFFFULL) |
                                        ((uint64_t)val << 32);
                return true;
            case RDNA4_MP0_C2PMSG_71:
            case RDNA4_MP0_C2PMSG_103:
                ctx->psp.ring_size = val;
                return true;
            default:
                return true;
        }
    }

    /* MP1 / SMU block */
    if (reg_dw >= RDNA4_MP1_SEG1_BASE && reg_dw < RDNA4_MP1_SEG1_BASE + 0x200u) {
        const uint32_t off = reg_dw - RDNA4_MP1_SEG1_BASE;
        switch (off) {
            case RDNA4_MP1_C2PMSG_53:
                ctx->smu.c2pmsg_53 = val;
                return true;
            case RDNA4_MP1_C2PMSG_54:
                ctx->smu.c2pmsg_54 = val;
                return true;
            case RDNA4_MP1_C2PMSG_75:
                ctx->smu.c2pmsg_75 = val;
                ctx->smu.c2pmsg_54 = (val == 0x02u) ? RDNA4_SMU_RESP_OK : RDNA4_SMU_RESP_UNKNOWN_CMD;
                return true;
            case RDNA4_MP1_C2PMSG_82:
                ctx->smu.c2pmsg_82 = val;
                return true;
            case RDNA4_MP1_C2PMSG_90:
                ctx->smu.c2pmsg_90 = val;
                return true;
            case RDNA4_MP1_C2PMSG_66:
                smu_execute_ppsmc(ctx, val);
                return true;
            default:
                return true;
        }
    }

    return false;
}

bool rdna4_smu_fams2_configure(rdna4_psp_smu_ctx_t *ctx, bool enable, uint32_t stream_mask) {
    if (!ctx) return false;
    if (!enable || stream_mask == 0u) {
        ctx->smu.fams2_state = RDNA4_FAMS2_DISABLED;
        ctx->smu.fams2_stream_mask = 0u;
        ctx->smu.fams2_allow_uclk_pstate = false;
        return true;
    }
    if ((stream_mask & ~0xFu) != 0u) {
        return false;
    }
    ctx->smu.fams2_stream_mask = stream_mask;
    ctx->smu.fams2_state = RDNA4_FAMS2_ACTIVE;
    ctx->smu.fams2_allow_uclk_pstate = !ctx->smu.uclk_pinned;
    /* When FAMS2 enables UCLK P-state switching and UCLK is unpinned, allow lower UCLK */
    if (ctx->smu.fams2_allow_uclk_pstate) {
        ctx->smu.curr_clk_mhz[RDNA4_PPCLK_UCLK] = g_dpm_tables[RDNA4_PPCLK_UCLK][0];
    }
    return true;
}

bool rdna4_smu_fams2_is_active(const rdna4_psp_smu_ctx_t *ctx) {
    return ctx && ctx->smu.fams2_state == RDNA4_FAMS2_ACTIVE;
}

bool rdna4_smu_check_gc_awake(rdna4_psp_smu_ctx_t *ctx, uint32_t reg_dw) {
    if (!ctx) return true;
    if (ctx->smu.gfxoff_entered) {
        rdna4_trap_record_push(ctx->traps,
                               RDNA4_TRAP_GFXOFF_MMIO,
                               true,
                               0u,
                               reg_dw,
                               0u,
                               "smu/gfxoff",
                               "GC MMIO access attempted while GFXOFF is entered");
        return false;
    }
    return true;
}
