#include "dcn41_otg_timing.h"
#include "dcn41_io.h"

#pragma GCC poison float double

#define OTG_TIMING_PIPE_STRIDE 0x80u
#define OTG_TIMING_SEG_IDX     2u
#define OTG_COUNT_15BIT_MASK   0x7FFFu

struct otg_reg_meta {
    const char *label;
    uint32_t    inst0_offset;
};

static const struct otg_reg_meta otg_writable_table[DCN41_TIMING_W_COUNT] = {
    { "OTG_H_TOTAL",           0x1b2au },
    { "OTG_H_SYNC_A",          0x1b2cu },
    { "OTG_H_BLANK_START_END", 0x1b2bu },
    { "OTG_H_SYNC_A_CNTL",     0x1b2du },
    { "OTG_V_TOTAL",           0x1b2fu },
    { "OTG_V_TOTAL_MIN",       0x1b30u },
    { "OTG_V_TOTAL_MAX",       0x1b31u },
    { "OTG_V_SYNC_A",          0x1b39u },
    { "OTG_V_BLANK_START_END", 0x1b38u },
    { "OTG_V_SYNC_A_CNTL",     0x1b3au },
    { "OTG_H_TIMING_CNTL",     0x1b2eu },
    { "OTG_VSTARTUP_PARAM",    0x1b85u },
    { "OTG_VUPDATE_PARAM",     0x1b86u },
    { "OTG_VREADY_PARAM",      0x1b87u }
};

static const struct otg_reg_meta otg_readonly_table[DCN41_TIMING_R_COUNT] = {
    { "OTG_CONTROL",            0x1b43u },
    { "OTG_V_TOTAL_CONTROL",    0x1b33u },
    { "OTG_INTERLACE_CONTROL",  0x1b45u },
    { "OTG_STEREO_CONTROL",     0x1b55u },
    { "OTG_GLOBAL_CONTROL0",    0x1b8eu },
    { "OTG_MASTER_UPDATE_LOCK", 0x1b89u }
};

const char *dcn41_timing_w_name(uint32_t idx)
{
    if (idx >= (uint32_t)DCN41_TIMING_W_COUNT) {
        return "?";
    }
    return otg_writable_table[idx].label;
}

const char *dcn41_timing_r_name(uint32_t idx)
{
    if (idx >= (uint32_t)DCN41_TIMING_R_COUNT) {
        return "?";
    }
    return otg_readonly_table[idx].label;
}

uint32_t dcn41_timing_w_offset(uint32_t idx)
{
    if (idx >= (uint32_t)DCN41_TIMING_W_COUNT) {
        return DCN41_BAD_OFFSET;
    }
    return otg_writable_table[idx].inst0_offset;
}

uint32_t dcn41_timing_r_offset(uint32_t idx)
{
    if (idx >= (uint32_t)DCN41_TIMING_R_COUNT) {
        return DCN41_BAD_OFFSET;
    }
    return otg_readonly_table[idx].inst0_offset;
}

int dcn41_otg_read_timing(struct dcn41_dev *dev, uint32_t pipe,
                          struct dcn41_otg_timing *snap)
{
    if (snap == NULL) {
        return DCN41_E_ARG;
    }
    snap->valid = 0u;

    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    snap->otg = pipe;
    uint32_t stride = OTG_TIMING_PIPE_STRIDE * pipe;

    for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_W_COUNT; ++i) {
        uint32_t reg = dcn41_abs(dev, otg_writable_table[i].inst0_offset + stride,
                                 OTG_TIMING_SEG_IDX);
        int rc = dcn41_read(dev, reg, &snap->w[i]);
        if (rc != DCN41_OK) {
            return rc;
        }
    }

    for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_R_COUNT; ++i) {
        uint32_t reg = dcn41_abs(dev, otg_readonly_table[i].inst0_offset + stride,
                                 OTG_TIMING_SEG_IDX);
        int rc = dcn41_read(dev, reg, &snap->r[i]);
        if (rc != DCN41_OK) {
            return rc;
        }
    }

    uint32_t fc = 0u;
    if (dcn41_otg_get_frame_count(dev, pipe, &fc) == DCN41_OK) {
        snap->frame_count = fc;
    } else {
        snap->frame_count = 0u;
    }

    snap->valid = 1u;
    return DCN41_OK;
}

int dcn41_otg_write_timing(struct dcn41_dev *dev, uint32_t pipe,
                           const struct dcn41_otg_timing *snap)
{
    if (snap == NULL) {
        return DCN41_E_ARG;
    }
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }
    if (snap->valid == 0u || snap->otg != pipe) {
        return DCN41_E_ARG;
    }

    uint32_t stride = OTG_TIMING_PIPE_STRIDE * pipe;
    uint32_t resolved[DCN41_TIMING_W_COUNT];

    for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_W_COUNT; ++i) {
        resolved[i] = dcn41_abs(dev, otg_writable_table[i].inst0_offset + stride,
                                OTG_TIMING_SEG_IDX);
        if (resolved[i] == DCN41_BAD_OFFSET) {
            return DCN41_E_WINDOW;
        }
    }

    for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_W_COUNT; ++i) {
        int rc = dcn41_write(dev, resolved[i], snap->w[i]);
        if (rc != DCN41_OK) {
            return rc;
        }
    }
    return DCN41_OK;
}

uint32_t dcn41_otg_timing_diff(const struct dcn41_otg_timing *lhs,
                               const struct dcn41_otg_timing *rhs,
                               uint32_t *first_w, uint32_t *first_r)
{
    uint32_t w_idx = (uint32_t)DCN41_TIMING_W_COUNT;
    uint32_t r_idx = (uint32_t)DCN41_TIMING_R_COUNT;

    if (lhs == NULL || rhs == NULL) {
        if (first_w != NULL) {
            *first_w = w_idx;
        }
        if (first_r != NULL) {
            *first_r = r_idx;
        }
        return 0xFFFFFFFFu;
    }

    uint32_t diffs = 0u;
    for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_W_COUNT; ++i) {
        if (lhs->w[i] != rhs->w[i]) {
            if (w_idx == (uint32_t)DCN41_TIMING_W_COUNT) {
                w_idx = i;
            }
            diffs += 1u;
        }
    }
    for (uint32_t i = 0u; i < (uint32_t)DCN41_TIMING_R_COUNT; ++i) {
        if (lhs->r[i] != rhs->r[i]) {
            if (r_idx == (uint32_t)DCN41_TIMING_R_COUNT) {
                r_idx = i;
            }
            diffs += 1u;
        }
    }

    if (first_w != NULL) {
        *first_w = w_idx;
    }
    if (first_r != NULL) {
        *first_r = r_idx;
    }
    return diffs;
}

int dcn41_otg_timing_adjust_v_total(struct dcn41_otg_timing *snap, int32_t delta)
{
    if (snap == NULL || snap->valid == 0u || delta == 0) {
        return DCN41_E_ARG;
    }
    if (delta > DCN41_VTOTAL_MAX_DELTA || delta < -DCN41_VTOTAL_MAX_DELTA) {
        return DCN41_E_ARG;
    }

    uint32_t cur_vtot = snap->w[DCN41_TW_V_TOTAL] & OTG_COUNT_15BIT_MASK;
    uint32_t vb_start = snap->w[DCN41_TW_V_BLANK_START_END] & OTG_COUNT_15BIT_MASK;
    int64_t next_vtot = (int64_t)cur_vtot + (int64_t)delta;

    if (next_vtot <= (int64_t)vb_start || next_vtot < 0 || next_vtot > (int64_t)OTG_COUNT_15BIT_MASK) {
        return DCN41_E_ARG;
    }

    snap->w[DCN41_TW_V_TOTAL] =
        (snap->w[DCN41_TW_V_TOTAL] & ~OTG_COUNT_15BIT_MASK) |
        ((uint32_t)next_vtot & OTG_COUNT_15BIT_MASK);
    return DCN41_OK;
}

void dcn41_otg_timing_decode(const struct dcn41_otg_timing *snap,
                             struct dcn41_timing_decoded *out)
{
    if (snap == NULL || out == NULL) {
        return;
    }

    uint32_t hb_reg = snap->w[DCN41_TW_H_BLANK_START_END];
    uint32_t vb_reg = snap->w[DCN41_TW_V_BLANK_START_END];
    uint32_t vupd   = snap->w[DCN41_TW_VUPDATE_PARAM];

    out->h_total = (snap->w[DCN41_TW_H_TOTAL] & OTG_COUNT_15BIT_MASK) + 1u;
    out->v_total = (snap->w[DCN41_TW_V_TOTAL] & OTG_COUNT_15BIT_MASK) + 1u;

    out->h_blank_start = hb_reg & OTG_COUNT_15BIT_MASK;
    out->h_blank_end   = (hb_reg >> 16) & OTG_COUNT_15BIT_MASK;
    out->v_blank_start = vb_reg & OTG_COUNT_15BIT_MASK;
    out->v_blank_end   = (vb_reg >> 16) & OTG_COUNT_15BIT_MASK;

    out->h_active = (out->h_blank_start > out->h_blank_end)
                        ? (out->h_blank_start - out->h_blank_end)
                        : 0u;
    out->v_active = (out->v_blank_start > out->v_blank_end)
                        ? (out->v_blank_start - out->v_blank_end)
                        : 0u;

    out->h_sync_width = (snap->w[DCN41_TW_H_SYNC_A] >> 16) & OTG_COUNT_15BIT_MASK;
    out->v_sync_width = (snap->w[DCN41_TW_V_SYNC_A] >> 16) & OTG_COUNT_15BIT_MASK;

    out->vstartup       = snap->w[DCN41_TW_VSTARTUP_PARAM] & 0x3FFu;
    out->vupdate_offset = vupd & 0xFFFFu;
    out->vupdate_width  = (vupd >> 16) & 0x3FFu;
    out->vready_offset  = snap->w[DCN41_TW_VREADY_PARAM] & 0xFFFFu;

    out->master_en        = (uint8_t)(snap->r[DCN41_TR_OTG_CONTROL] & 0x1u);
    out->update_lock_held = (uint8_t)(snap->r[DCN41_TR_MASTER_UPDATE_LOCK] & 0x1u);
}
