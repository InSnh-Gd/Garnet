#include "dcn41_io.h"

#pragma GCC poison float double

int dcn41_otg_lock(struct dcn41_dev *dev, uint32_t pipe)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t reg_ctrl2 = DCN41_ADDR_I(dev, DCN41_OTG_OTG_GLOBAL_CONTROL2, pipe);
    uint32_t reg_lock  = DCN41_ADDR_I(dev, DCN41_OTG_OTG_MASTER_UPDATE_LOCK, pipe);
    if (reg_ctrl2 == DCN41_BAD_OFFSET || reg_lock == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    int rc = dcn41_update(dev, reg_ctrl2,
                          DCN41_M(DCN41_OTG_OTG_GLOBAL_CONTROL2, OTG_MASTER_UPDATE_LOCK_SEL),
                          DCN41_FV(DCN41_OTG_OTG_GLOBAL_CONTROL2, OTG_MASTER_UPDATE_LOCK_SEL, pipe));
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_set(dev, reg_lock, 0u,
                   DCN41_M(DCN41_OTG_OTG_MASTER_UPDATE_LOCK, OTG_MASTER_UPDATE_LOCK),
                   DCN41_FV(DCN41_OTG_OTG_MASTER_UPDATE_LOCK, OTG_MASTER_UPDATE_LOCK, 1u));
    if (rc != DCN41_OK) {
        return rc;
    }

    /* Bounded 1000 us wait (200 x 5 us) so VUPDATE clears cleanly at 120/160 Hz
     * without leaving 2:1 ODM dual-HUBP flips unlocked. */
    rc = dcn41_wait(dev, reg_lock,
                    DCN41_OTG_OTG_MASTER_UPDATE_LOCK__UPDATE_LOCK_STATUS_MASK,
                    DCN41_OTG_OTG_MASTER_UPDATE_LOCK__UPDATE_LOCK_STATUS__SHIFT,
                    1u, 5u, 200u);
    if (rc != DCN41_OK) {
        (void)dcn41_otg_unlock(dev, pipe);
    }
    return rc;
}

int dcn41_otg_unlock(struct dcn41_dev *dev, uint32_t pipe)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    return dcn41_set(dev,
                     DCN41_ADDR_I(dev, DCN41_OTG_OTG_MASTER_UPDATE_LOCK, pipe),
                     0u,
                     DCN41_M(DCN41_OTG_OTG_MASTER_UPDATE_LOCK, OTG_MASTER_UPDATE_LOCK),
                     DCN41_FV(DCN41_OTG_OTG_MASTER_UPDATE_LOCK, OTG_MASTER_UPDATE_LOCK, 0u));
}

int dcn41_otg_get_position(struct dcn41_dev *dev, uint32_t pipe,
                           struct dcn41_otg_position *pos)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pos == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t hv_word = 0u;
    int rc = dcn41_read(dev, DCN41_ADDR_I(dev, DCN41_OTG_OTG_STATUS_POSITION, pipe), &hv_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t nom_v = 0u;
    rc = dcn41_get(dev,
                   DCN41_ADDR_I(dev, DCN41_OTG_OTG_NOM_VERT_POSITION, pipe),
                   DCN41_OTG_OTG_NOM_VERT_POSITION__OTG_VERT_COUNT_NOM_MASK,
                   DCN41_OTG_OTG_NOM_VERT_POSITION__OTG_VERT_COUNT_NOM__SHIFT,
                   &nom_v);
    if (rc != DCN41_OK) {
        return rc;
    }

    pos->horizontal_count = DCN41_FG(DCN41_OTG_OTG_STATUS_POSITION, OTG_HORZ_COUNT, hv_word);
    pos->vertical_count   = DCN41_FG(DCN41_OTG_OTG_STATUS_POSITION, OTG_VERT_COUNT, hv_word);
    pos->nominal_vcount   = nom_v;
    return DCN41_OK;
}

int dcn41_otg_get_frame_count(struct dcn41_dev *dev, uint32_t pipe, uint32_t *out_cnt)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_cnt == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    return dcn41_get(dev,
                     DCN41_ADDR_I(dev, DCN41_OTG_OTG_STATUS_FRAME_COUNT, pipe),
                     DCN41_OTG_OTG_STATUS_FRAME_COUNT__OTG_FRAME_COUNT_MASK,
                     DCN41_OTG_OTG_STATUS_FRAME_COUNT__OTG_FRAME_COUNT__SHIFT,
                     out_cnt);
}

int dcn41_otg_get_scanoutpos(struct dcn41_dev *dev, uint32_t pipe,
                             uint32_t *vb_start, uint32_t *vb_end,
                             uint32_t *hpos, uint32_t *vpos)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (vb_start == NULL || vb_end == NULL || hpos == NULL || vpos == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t vblank_word = 0u;
    int rc = dcn41_read(dev, DCN41_ADDR_I(dev, DCN41_OTG_OTG_V_BLANK_START_END, pipe), &vblank_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    struct dcn41_otg_position pos;
    rc = dcn41_otg_get_position(dev, pipe, &pos);
    if (rc != DCN41_OK) {
        return rc;
    }

    *vb_start = DCN41_FG(DCN41_OTG_OTG_V_BLANK_START_END, OTG_V_BLANK_START, vblank_word);
    *vb_end   = DCN41_FG(DCN41_OTG_OTG_V_BLANK_START_END, OTG_V_BLANK_END, vblank_word);
    *hpos     = pos.horizontal_count;
    *vpos     = pos.vertical_count;
    return DCN41_OK;
}

int dcn41_otg_get_active_size(struct dcn41_dev *dev, uint32_t pipe,
                              bool *out_en, uint32_t *out_w, uint32_t *out_h)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_en == NULL || out_w == NULL || out_h == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t master_en = 0u;
    int rc = dcn41_get(dev,
                       DCN41_ADDR_I(dev, DCN41_OTG_OTG_CONTROL, pipe),
                       DCN41_OTG_OTG_CONTROL__OTG_MASTER_EN_MASK,
                       DCN41_OTG_OTG_CONTROL__OTG_MASTER_EN__SHIFT,
                       &master_en);
    if (rc != DCN41_OK) {
        return rc;
    }

    *out_en = (master_en != 0u);
    if (master_en == 0u) {
        return DCN41_OK;
    }

    uint32_t vb_word = 0u;
    rc = dcn41_read(dev, DCN41_ADDR_I(dev, DCN41_OTG_OTG_V_BLANK_START_END, pipe), &vb_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t hb_word = 0u;
    rc = dcn41_read(dev, DCN41_ADDR_I(dev, DCN41_OTG_OTG_H_BLANK_START_END, pipe), &hb_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t v_start = DCN41_FG(DCN41_OTG_OTG_V_BLANK_START_END, OTG_V_BLANK_START, vb_word);
    uint32_t v_end   = DCN41_FG(DCN41_OTG_OTG_V_BLANK_START_END, OTG_V_BLANK_END, vb_word);
    uint32_t h_start = DCN41_FG(DCN41_OTG_OTG_H_BLANK_START_END, OTG_H_BLANK_START, hb_word);
    uint32_t h_end   = DCN41_FG(DCN41_OTG_OTG_H_BLANK_START_END, OTG_H_BLANK_END, hb_word);

    *out_w = h_start - h_end;
    *out_h = v_start - v_end;
    return DCN41_OK;
}

int dcn41_otg_is_counter_moving(struct dcn41_dev *dev, uint32_t pipe, bool *out_moving)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_moving == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    struct dcn41_otg_position first;
    int rc = dcn41_otg_get_position(dev, pipe, &first);
    if (rc != DCN41_OK) {
        return rc;
    }

    struct dcn41_otg_position second;
    rc = dcn41_otg_get_position(dev, pipe, &second);
    if (rc != DCN41_OK) {
        return rc;
    }

    *out_moving = (first.horizontal_count != second.horizontal_count) ||
                  (first.vertical_count != second.vertical_count);
    return DCN41_OK;
}

int dcn41_otg_get_totals(struct dcn41_dev *dev, uint32_t pipe,
                         uint32_t *out_h, uint32_t *out_v)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_h == NULL || out_v == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t h_tot = 0u;
    int rc = dcn41_get(dev,
                       DCN41_ADDR_I(dev, DCN41_OTG_OTG_H_TOTAL, pipe),
                       DCN41_OTG_OTG_H_TOTAL__OTG_H_TOTAL_MASK,
                       DCN41_OTG_OTG_H_TOTAL__OTG_H_TOTAL__SHIFT,
                       &h_tot);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t v_tot = 0u;
    rc = dcn41_get(dev,
                       DCN41_ADDR_I(dev, DCN41_OTG_OTG_V_TOTAL, pipe),
                       DCN41_OTG_OTG_V_TOTAL__OTG_V_TOTAL_MASK,
                       DCN41_OTG_OTG_V_TOTAL__OTG_V_TOTAL__SHIFT,
                       &v_tot);
    if (rc != DCN41_OK) {
        return rc;
    }

    *out_h = h_tot;
    *out_v = v_tot;
    return DCN41_OK;
}
