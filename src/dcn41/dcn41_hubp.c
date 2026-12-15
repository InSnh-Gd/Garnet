#include "dcn41_io.h"

#pragma GCC poison float double

#define HUBP_MC_ADDR_BOUND (1ull << 48)
#define HUBP_BUS_DEAD_WORD 0xFFFFFFFFu

static int hubp_read_guarded(struct dcn41_dev *dev, uint32_t reg, uint32_t *out)
{
    uint32_t raw = 0u;
    int rc = dcn41_read(dev, reg, &raw);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (raw == HUBP_BUS_DEAD_WORD) {
        return DCN41_E_HW;
    }
    *out = raw;
    return DCN41_OK;
}

static bool hubp_addr_allowed(const struct dcn41_dev *dev, uint64_t addr, uint32_t vmid)
{
    if (addr == 0u || addr >= HUBP_MC_ADDR_BOUND) {
        return false;
    }
    if (vmid != 0u) {
        if ((addr & 0xFFull) != 0u) {
            return false;
        }
    } else if (dev->scanout_hi != 0u) {
        if (addr < dev->scanout_lo || addr >= dev->scanout_hi) {
            return false;
        }
    }
    if (dev->flip_exact_n != 0u) {
        bool matched = false;
        for (uint32_t k = 0u; k < dev->flip_exact_n; ++k) {
            if (dev->flip_exact[k] == addr) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            return false;
        }
    }
    return true;
}

int dcn41_hubp_require_linear(struct dcn41_dev *dev, uint32_t pipe)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t tiling_word = 0u;
    int rc = hubp_read_guarded(dev, DCN41_ADDR_I(dev, DCN41_HUBP_DCSURF_TILING_CONFIG, pipe), &tiling_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t surf_ctrl = 0u;
    rc = hubp_read_guarded(dev, DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, pipe), &surf_ctrl);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t sw_mode = DCN41_FG(DCN41_HUBP_DCSURF_TILING_CONFIG, SW_MODE, tiling_word);
    uint32_t dcc_bits = surf_ctrl &
        (DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, PRIMARY_SURFACE_DCC_EN) |
         DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, SECONDARY_SURFACE_DCC_EN));

    if (sw_mode != 0u || dcc_bits != 0u) {
        return DCN41_E_STATE;
    }
    return DCN41_OK;
}

int dcn41_hubp_require_supported_tiling(struct dcn41_dev *dev, uint32_t pipe)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t tiling_word = 0u;
    int rc = hubp_read_guarded(dev, DCN41_ADDR_I(dev, DCN41_HUBP_DCSURF_TILING_CONFIG, pipe), &tiling_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t surf_ctrl = 0u;
    rc = hubp_read_guarded(dev, DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, pipe), &surf_ctrl);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t sw_mode = DCN41_FG(DCN41_HUBP_DCSURF_TILING_CONFIG, SW_MODE, tiling_word);
    uint32_t pri_dcc = surf_ctrl & DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, PRIMARY_SURFACE_DCC_EN);
    uint32_t sec_dcc = surf_ctrl & DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, SECONDARY_SURFACE_DCC_EN);

    if (sec_dcc != 0u) {
        return DCN41_E_STATE;
    }
    if (sw_mode == 0u) {
        return (pri_dcc == 0u) ? DCN41_OK : DCN41_E_STATE;
    }
    if (sw_mode == 3u) {
        return DCN41_OK;
    }
    return DCN41_E_STATE;
}

int dcn41_hubp_set_sw_mode(struct dcn41_dev *dev, uint32_t pipe, uint32_t sw_mode)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }
    if (sw_mode != 0u && sw_mode != 3u) {
        return DCN41_E_ARG;
    }

    uint32_t r_tile = DCN41_ADDR_I(dev, DCN41_HUBP_DCSURF_TILING_CONFIG, pipe);
    if (r_tile == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    uint32_t cur = 0u;
    int rc = hubp_read_guarded(dev, r_tile, &cur);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (DCN41_FG(DCN41_HUBP_DCSURF_TILING_CONFIG, SW_MODE, cur) == sw_mode) {
        return DCN41_OK;
    }
    return dcn41_update(dev, r_tile,
                        DCN41_M(DCN41_HUBP_DCSURF_TILING_CONFIG, SW_MODE),
                        DCN41_FV(DCN41_HUBP_DCSURF_TILING_CONFIG, SW_MODE, sw_mode));
}

int dcn41_hubp_set_dcc_mcache(struct dcn41_dev *dev, uint32_t pipe, bool dcc_en,
                              uint32_t mcache_id_first, uint32_t mcache_id_second,
                              uint32_t split_location)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }
    if (dcc_en) {
        if (mcache_id_first >= 8u ||
            (mcache_id_second >= 8u && mcache_id_second != 0xFu) ||
            split_location > 0xFFFFu) {
            return DCN41_E_ARG;
        }
    }

    uint32_t r_mcache = DCN41_ADDR_I(dev, DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, pipe);
    uint32_t r_split  = DCN41_ADDR_I(dev, DCN41_HUBP_DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE, pipe);
    uint32_t r_sctl   = DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, pipe);
    if (r_mcache == DCN41_BAD_OFFSET || r_split == DCN41_BAD_OFFSET || r_sctl == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    uint32_t mcache_val = 0xFFFFFFFFu;
    uint32_t split_val  = 0xFFFFFFFFu;
    if (dcc_en) {
        mcache_val =
            DCN41_FV(DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, MCACHEID_REG_READ_1H_P0, mcache_id_first) |
            DCN41_FV(DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, MCACHEID_REG_READ_2H_P0, mcache_id_second) |
            DCN41_FV(DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, MCACHEID_REG_READ_1H_P1, 0xFu) |
            DCN41_FV(DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, MCACHEID_REG_READ_2H_P1, 0xFu) |
            DCN41_FV(DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, MCACHEID_MALL_PREF_1H_P0, 0xFu) |
            DCN41_FV(DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, MCACHEID_MALL_PREF_2H_P0, 0xFu) |
            DCN41_FV(DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, MCACHEID_MALL_PREF_1H_P1, 0xFu) |
            DCN41_FV(DCN41_HUBP_DCHUBP_MCACHEID_CONFIG, MCACHEID_MALL_PREF_2H_P1, 0xFu);
        split_val =
            DCN41_FV(DCN41_HUBP_DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE,
                     VIEWPORT_MCACHE_SPLIT_COORDINATE, split_location) |
            DCN41_FV(DCN41_HUBP_DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE,
                     VIEWPORT_MCACHE_SPLIT_COORDINATE_C, 0xFFFFu);
    }

    int rc = dcn41_write(dev, r_mcache, mcache_val);
    if (rc != DCN41_OK) {
        return rc;
    }
    rc = dcn41_write(dev, r_split, split_val);
    if (rc != DCN41_OK) {
        return rc;
    }
    return dcn41_update(dev, r_sctl,
                        DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, PRIMARY_SURFACE_DCC_EN) |
                        DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, SECONDARY_SURFACE_DCC_EN),
                        DCN41_FV(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, PRIMARY_SURFACE_DCC_EN,
                                 dcc_en ? 1u : 0u));
}

int dcn41_hubp_program_flip(struct dcn41_dev *dev, uint32_t pipe,
                            uint64_t addr, uint32_t vmid,
                            bool is_tmz, bool is_immediate)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }
    uint32_t max_vmid = DCN41_HUBPREQ_VMID_SETTINGS_0__VMID_MASK >>
                        DCN41_HUBPREQ_VMID_SETTINGS_0__VMID__SHIFT;
    if (vmid > max_vmid) {
        return DCN41_E_ARG;
    }
    if (!hubp_addr_allowed(dev, addr, vmid)) {
        return DCN41_E_ADDR;
    }

    uint32_t r_flip = DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, pipe);
    uint32_t r_vmid = DCN41_ADDR_I(dev, DCN41_HUBPREQ_VMID_SETTINGS_0, pipe);
    uint32_t r_sctl = DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, pipe);
    uint32_t r_hi   = DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, pipe);
    uint32_t r_lo   = DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS, pipe);

    if (r_flip == DCN41_BAD_OFFSET || r_vmid == DCN41_BAD_OFFSET ||
        r_sctl == DCN41_BAD_OFFSET || r_hi == DCN41_BAD_OFFSET ||
        r_lo == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    int rc = dcn41_update(dev, r_flip,
                          DCN41_M(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, SURFACE_FLIP_TYPE),
                          DCN41_FV(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, SURFACE_FLIP_TYPE,
                                   is_immediate ? 1u : 0u));
    if (rc != DCN41_OK) {
        return rc;
    }

    if (!is_immediate) {
        rc = dcn41_update(dev, r_vmid,
                          DCN41_M(DCN41_HUBPREQ_VMID_SETTINGS_0, VMID),
                          DCN41_FV(DCN41_HUBPREQ_VMID_SETTINGS_0, VMID, vmid));
        if (rc != DCN41_OK) {
            return rc;
        }
    }

    rc = dcn41_update(dev, r_flip,
                      DCN41_M(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, SURFACE_FLIP_MODE_FOR_STEREOSYNC),
                      DCN41_FV(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, SURFACE_FLIP_MODE_FOR_STEREOSYNC, 0u));
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_update(dev, r_flip,
                      DCN41_M(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, SURFACE_FLIP_IN_STEREOSYNC),
                      DCN41_FV(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, SURFACE_FLIP_IN_STEREOSYNC, 0u));
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_update(dev, r_sctl,
                      DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, PRIMARY_SURFACE_TMZ),
                      DCN41_FV(DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL, PRIMARY_SURFACE_TMZ,
                               is_tmz ? 1u : 0u));
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_set(dev, r_hi, 0u,
                   DCN41_M(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, PRIMARY_SURFACE_ADDRESS_HIGH),
                   DCN41_FV(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, PRIMARY_SURFACE_ADDRESS_HIGH,
                            (uint32_t)(addr >> 32)));
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_set(dev, r_lo, 0u,
                   DCN41_M(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS, PRIMARY_SURFACE_ADDRESS),
                   DCN41_FV(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS, PRIMARY_SURFACE_ADDRESS,
                            (uint32_t)addr));
    if (rc != DCN41_OK) {
        return rc;
    }

    dev->hubp_request_addr[pipe] = addr;
    dev->hubp_request_valid[pipe] = 1u;
    return DCN41_OK;
}

int dcn41_hubp_is_flip_pending(struct dcn41_dev *dev, uint32_t pipe,
                               bool *out_pending, uint64_t *out_earliest)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_pending == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }
    if (dev->hubp_power_gated[pipe] != 0u) {
        *out_pending = false;
        return DCN41_OK;
    }

    uint32_t flip_word = 0u;
    int rc = hubp_read_guarded(dev, DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, pipe), &flip_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t lo_word = 0u;
    rc = dcn41_read(dev, DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE, pipe), &lo_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t hi_word = 0u;
    rc = hubp_read_guarded(dev, DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE_HIGH, pipe), &hi_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t hw_pend = DCN41_FG(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL, SURFACE_FLIP_PENDING, flip_word);
    uint32_t addr_lo = DCN41_FG(DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE,
                                SURFACE_EARLIEST_INUSE_ADDRESS, lo_word);
    uint32_t addr_hi = DCN41_FG(DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE_HIGH,
                                SURFACE_EARLIEST_INUSE_ADDRESS_HIGH, hi_word);

    uint64_t earliest = ((uint64_t)addr_hi << 32) | (uint64_t)addr_lo;
    if (out_earliest != NULL) {
        *out_earliest = earliest;
    }
    *out_pending = (hw_pend != 0u) || (earliest != dev->hubp_request_addr[pipe]);

    return (dev->hubp_request_valid[pipe] != 0u) ? DCN41_OK : DCN41_E_NOREQ;
}

int dcn41_hubp_set_flip_int(struct dcn41_dev *dev, uint32_t pipe)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    return dcn41_update(dev,
                        DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, pipe),
                        DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, SURFACE_FLIP_INT_MASK),
                        DCN41_FV(DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, SURFACE_FLIP_INT_MASK, 1u));
}

int dcn41_hubp_in_blank(struct dcn41_dev *dev, uint32_t pipe, bool *out_blank)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_blank == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t field = 0u;
    int rc = dcn41_get(dev,
                       DCN41_ADDR_I(dev, DCN41_HUBP_DCHUBP_CNTL, pipe),
                       DCN41_HUBP_DCHUBP_CNTL__HUBP_IN_BLANK_MASK,
                       DCN41_HUBP_DCHUBP_CNTL__HUBP_IN_BLANK__SHIFT,
                       &field);
    if (rc != DCN41_OK) {
        return rc;
    }
    *out_blank = (field != 0u);
    return DCN41_OK;
}

int dcn41_hubp_read_primary_addr(struct dcn41_dev *dev, uint32_t pipe, uint64_t *out_addr)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_addr == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t hi_word = 0u;
    int rc = hubp_read_guarded(dev, DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, pipe),
                               &hi_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t lo_word = 0u;
    rc = dcn41_read(dev, DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS, pipe), &lo_word);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t hi_part = DCN41_FG(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH,
                                PRIMARY_SURFACE_ADDRESS_HIGH, hi_word);
    uint32_t lo_part = DCN41_FG(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS,
                                PRIMARY_SURFACE_ADDRESS, lo_word);

    *out_addr = ((uint64_t)hi_part << 32) | (uint64_t)lo_part;
    return DCN41_OK;
}
