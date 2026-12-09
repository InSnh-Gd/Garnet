// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_LIVERASTER_H
#define GARNET_DCN_LIVERASTER_H

#include <stddef.h>
#include <stdint.h>

extern "C" {
#include "dcn41.h"
#include "dcn41_modes.h"
}

#include "scanout_full.h"

enum {
    RDNA4LR_NONE = 0u,
    RDNA4LR_READY = 1u,
    RDNA4LR_FAILED = 2u,
};

// Instance-0 HUBP/HUBPREQ and ODM register offsets inside BASE_IDX 2 (DMU seg2).
enum : uint32_t {
    RDNA4LR_OFF_SURF_CONFIG = 0x05e5u,
    RDNA4LR_OFF_TILING_CONFIG = 0x05e7u,
    RDNA4LR_OFF_VIEWPORT_START = 0x05e9u,
    RDNA4LR_OFF_VIEWPORT_DIM = 0x05ebu,
    RDNA4LR_OFF_SURF_PITCH = 0x0607u,
    RDNA4LR_HUBP_STRIDE = 0x00dcu,
    RDNA4LR_OFF_OPTC0_DATA_SRC_SEL = 0x1acbu,
    RDNA4LR_ODM_STRIDE = 0x0010u,
};

typedef struct {
    struct dcn41_dev d;
    uint32_t state;
    int init_rc;
} rdna4lr_ro;

static inline void rdna4lr_wreg_refuse(void *opaque, uint32_t regDword, uint32_t regVal) {
    (void)opaque;
    (void)regDword;
    (void)regVal;
}

static inline void rdna4lr_udelay_none(void *opaque, uint32_t microsecs) {
    (void)opaque;
    (void)microsecs;
}

static inline uint32_t rdna4lr_ro_build(rdna4lr_ro *ctx,
                                        void *opaque,
                                        dcn41_rreg_fn reader,
                                        const uint32_t segBases[DCN41_NUM_SEGS],
                                        uint32_t mmioDwords) {
    if (!ctx) {
        return 0u;
    }
    if (ctx->state != RDNA4LR_NONE) {
        return (ctx->state == RDNA4LR_READY) ? 1u : 0u;
    }
    if (!reader || !segBases || mmioDwords == 0u) {
        ctx->init_rc = DCN41_E_ARG;
        ctx->state = RDNA4LR_FAILED;
        return 0u;
    }
    const int rc = dcn41_dev_init(&ctx->d, opaque, reader, rdna4lr_wreg_refuse,
                                  rdna4lr_udelay_none, segBases, mmioDwords, 0u);
    ctx->init_rc = rc;
    ctx->state = (rc == DCN41_OK) ? RDNA4LR_READY : RDNA4LR_FAILED;
    return (ctx->state == RDNA4LR_READY) ? 1u : 0u;
}

static inline uint32_t rdna4lr_rd2(rdna4lr_ro *ctx, uint32_t seg2Off, uint32_t *valOut) {
    const uint32_t absDword = dcn41_abs(&ctx->d, seg2Off, 2u);
    if (absDword == DCN41_BAD_OFFSET) {
        return 0u;
    }
    *valOut = ctx->d.rreg(ctx->d.cookie, absDword);
    return 1u;
}

static inline uint32_t rdna4lr_dp_clock(rdna4lr_ro *ctx, uint32_t pipeIdx, uint64_t *clkHzOut) {
    if (!ctx || ctx->state != RDNA4LR_READY || pipeIdx >= DCN41_NUM_PIPES || !clkHzOut) {
        return 0u;
    }
    struct dcn41_dev *hw = &ctx->d;
    const uint32_t seg1Offs[4] = {
        0x80u + pipeIdx * 4u,
        0x6fu,
        0x81u + pipeIdx * 4u,
        0x82u + pipeIdx * 4u,
    };

    uint32_t sampleA[4] = { 0u, 0u, 0u, 0u };
    uint32_t sampleB[4] = { 0u, 0u, 0u, 0u };
    for (uint32_t round = 0u; round < 2u; ++round) {
        uint32_t *dst = (round == 0u) ? sampleA : sampleB;
        for (uint32_t k = 0u; k < 4u; ++k) {
            const uint32_t absAddr = dcn41_abs_rd(hw, seg1Offs[k], 1u);
            if (absAddr == DCN41_BAD_OFFSET) {
                return 0u;
            }
            const uint32_t raw = hw->rreg(hw->cookie, absAddr);
            if (raw == 0xFFFFFFFFu) {
                return 0u;
            }
            dst[k] = raw;
        }
    }

    const uint32_t intShift = pipeIdx * 5u + 1u;
    const uint32_t intMask = 0xFu << intShift;
    const bool stable = ((sampleA[0] & 0x1093u) == (sampleB[0] & 0x1093u)) &&
                        ((sampleA[1] & intMask) == (sampleB[1] & intMask)) &&
                        (sampleA[2] == sampleB[2]) &&
                        (sampleA[3] == sampleB[3]);
    if (!stable) {
        return 0u;
    }
    const uint32_t ctrl = sampleB[0];
    const uint32_t phase = sampleB[2];
    const uint32_t modulo = sampleB[3];
    if ((ctrl & 0x1090u) != 0x1090u || modulo == 0u || phase >= modulo) {
        return 0u;
    }

    const uint64_t intPart = static_cast<uint64_t>((sampleB[1] >> intShift) & 0xFu);
    const uint64_t hz = intPart * static_cast<uint64_t>(modulo) + static_cast<uint64_t>(phase);
    if (hz == 0ULL || hz > 4000000000ULL) {
        return 0u;
    }
    *clkHzOut = hz;
    return 1u;
}

static inline uint32_t rdna4lr_raster_matches(rdna4lr_ro *ctx,
                                              uint32_t pipeIdx,
                                              uint32_t expectW,
                                              uint32_t expectH,
                                              uint32_t expectHTot,
                                              uint32_t expectVTot) {
    if (!ctx || ctx->state != RDNA4LR_READY) {
        return 0u;
    }
    bool pipeOn = false;
    uint32_t actW = 0u;
    uint32_t actH = 0u;
    if (dcn41_otg_get_active_size(&ctx->d, pipeIdx, &pipeOn, &actW, &actH) != DCN41_OK || !pipeOn) {
        return 0u;
    }
    if (actW != expectW || actH != expectH) {
        return 0u;
    }
    uint32_t hTotM1 = 0u;
    uint32_t vTotM1 = 0u;
    if (dcn41_otg_get_totals(&ctx->d, pipeIdx, &hTotM1, &vTotM1) != DCN41_OK) {
        return 0u;
    }
    return ((hTotM1 + 1u) == expectHTot && (vTotM1 + 1u) == expectVTot) ? 1u : 0u;
}

static inline uint32_t rdna4lr_live(rdna4lr_ro *ctx,
                                    uint32_t *hActOut,
                                    uint32_t *vActOut,
                                    uint32_t *hTotOut,
                                    uint32_t *vTotOut,
                                    uint32_t *hFrontOut,
                                    uint32_t *hSyncOut,
                                    uint32_t *vFrontOut,
                                    uint32_t *vSyncOut,
                                    uint64_t *pixelClkHzOut) {
    if (!hActOut || !vActOut || !hTotOut || !vTotOut ||
        !hFrontOut || !hSyncOut || !vFrontOut || !vSyncOut || !pixelClkHzOut) {
        return 0u;
    }
    if (!ctx || ctx->state != RDNA4LR_READY) {
        return 0u;
    }

    struct dcn41_dev *hw = &ctx->d;
    int activePipe = -1;
    uint32_t actW = 0u;
    uint32_t actH = 0u;
    for (uint32_t idx = 0u; idx < DCN41_NUM_PIPES; ++idx) {
        bool pipeOn = false;
        uint32_t curW = 0u;
        uint32_t curH = 0u;
        if (dcn41_otg_get_active_size(hw, idx, &pipeOn, &curW, &curH) == DCN41_OK && pipeOn) {
            activePipe = static_cast<int>(idx);
            actW = curW;
            actH = curH;
            break;
        }
    }
    if (activePipe < 0 || actW == 0u || actH == 0u) {
        return 0u;
    }

    const uint32_t pipeIdx = static_cast<uint32_t>(activePipe);
    uint32_t hTotM1 = 0u;
    uint32_t vTotM1 = 0u;
    if (dcn41_otg_get_totals(hw, pipeIdx, &hTotM1, &vTotM1) != DCN41_OK) {
        return 0u;
    }
    const uint32_t hTotal = hTotM1 + 1u;
    const uint32_t vTotal = vTotM1 + 1u;

    uint64_t dtoHz = 0ULL;
    if (rdna4lr_dp_clock(ctx, pipeIdx, &dtoHz) != 0u) {
        const uint32_t pipeStride = pipeIdx * 0x80u;
        const uint32_t timingOffs[4] = { 0x1b2bu, 0x1b2cu, 0x1b38u, 0x1b39u };
        uint32_t regs[4] = { 0u, 0u, 0u, 0u };
        for (uint32_t k = 0u; k < 4u; ++k) {
            const uint32_t absAddr = dcn41_abs_rd(hw, timingOffs[k] + pipeStride, 2u);
            if (absAddr == DCN41_BAD_OFFSET) {
                return 0u;
            }
            const uint32_t raw = hw->rreg(hw->cookie, absAddr);
            if (raw == 0xFFFFFFFFu) {
                return 0u;
            }
            regs[k] = raw;
        }

        const uint32_t hBlankStart = regs[0] & 0x7FFFu;
        const uint32_t hBlankEnd = (regs[0] >> 16) & 0x7FFFu;
        const uint32_t hSyncStart = regs[1] & 0x7FFFu;
        const uint32_t hSyncEnd = (regs[1] >> 16) & 0x7FFFu;
        const uint32_t vBlankStart = regs[2] & 0x7FFFu;
        const uint32_t vBlankEnd = (regs[2] >> 16) & 0x7FFFu;
        const uint32_t vSyncStart = regs[3] & 0x7FFFu;
        const uint32_t vSyncEnd = (regs[3] >> 16) & 0x7FFFu;

        const bool geomSane = (hBlankStart > hBlankEnd) && (vBlankStart > vBlankEnd) &&
                              ((hBlankStart - hBlankEnd) == actW) &&
                              ((vBlankStart - vBlankEnd) == actH) &&
                              (hBlankStart <= hTotM1) && (vBlankStart <= vTotM1) &&
                              (hSyncEnd > hSyncStart) && (vSyncEnd > vSyncStart) &&
                              ((hTotal - hBlankStart) + (hSyncEnd - hSyncStart) <= (hTotal - actW)) &&
                              ((vTotal - vBlankStart) + (vSyncEnd - vSyncStart) <= (vTotal - actH));
        if (!geomSane) {
            return 0u;
        }

        uint64_t dtoHzConfirm = 0ULL;
        if (!rdna4lr_raster_matches(ctx, pipeIdx, actW, actH, hTotal, vTotal) ||
            !rdna4lr_dp_clock(ctx, pipeIdx, &dtoHzConfirm) ||
            dtoHzConfirm != dtoHz) {
            return 0u;
        }

        *hActOut = actW;
        *vActOut = actH;
        *hTotOut = hTotal;
        *vTotOut = vTotal;
        *hFrontOut = hTotal - hBlankStart;
        *hSyncOut = hSyncEnd - hSyncStart;
        *vFrontOut = vTotal - vBlankStart;
        *vSyncOut = vSyncEnd - vSyncStart;
        *pixelClkHzOut = dtoHz;
        return 1u;
    }

    const size_t modeCount = sizeof(dcn41_modes) / sizeof(dcn41_modes[0]);
    for (size_t idx = 0u; idx < modeCount; ++idx) {
        const struct dcn41_mode &row = dcn41_modes[idx];
        if (row.h_active == actW && row.v_active == actH &&
            row.h_total == hTotal && row.v_total == vTotal) {
            *hActOut = actW;
            *vActOut = actH;
            *hTotOut = hTotal;
            *vTotOut = vTotal;
            *hFrontOut = row.h_front;
            *hSyncOut = row.h_sync;
            *vFrontOut = row.v_front;
            *vSyncOut = row.v_sync;
            *pixelClkHzOut = static_cast<uint64_t>(row.pix_clk_100hz) * 100ULL;
            return 1u;
        }
    }
    return 0u;
}

static inline uint32_t rdna4lr_scan_surface(rdna4lr_ro *ctx, rdna4_sf_dcn *out) {
    if (!out) {
        return 0u;
    }
    memset(out, 0, sizeof(*out));
    out->lit_otg = 0xFFFFFFFFu;
    if (!ctx || ctx->state != RDNA4LR_READY) {
        return 0u;
    }

    struct dcn41_dev *hw = &ctx->d;
    for (uint32_t idx = 0u; idx < DCN41_NUM_PIPES; ++idx) {
        bool pipeOn = false;
        uint32_t w = 0u;
        uint32_t h = 0u;
        if (dcn41_otg_get_active_size(hw, idx, &pipeOn, &w, &h) != DCN41_OK) {
            return 0u;
        }
        if (pipeOn) {
            out->lit_otg = idx;
            break;
        }
    }

    if (out->lit_otg >= DCN41_NUM_PIPES) {
        out->dcn_ok = 1u;
        return 1u;
    }

    // Resolve the HUBP instance feeding lit_otg via ODM<lit_otg>_OPTC_DATA_SOURCE_SELECT.
    uint32_t srcSel = 0u;
    if (!rdna4lr_rd2(ctx, RDNA4LR_OFF_OPTC0_DATA_SRC_SEL + out->lit_otg * RDNA4LR_ODM_STRIDE, &srcSel)) {
        return 0u;
    }
    uint32_t hubp = out->lit_otg;
    if (srcSel != 0u && srcSel != 0xFFFFFFFFu) {
        const uint32_t seg0 = (srcSel >> 16) & 0x0Fu;
        if (seg0 >= DCN41_NUM_PIPES) {
            out->dcn_ok = 1u;
            return 1u;
        }
        hubp = seg0;
    }
    const uint32_t hubpOff = hubp * RDNA4LR_HUBP_STRIDE;

    uint32_t flipCtl = 0u;
    uint32_t earliestLo = 0u;
    uint32_t earliestHi = 0u;
    uint32_t primaryLo = 0u;
    uint32_t primaryHi = 0u;
    uint32_t surfCfg = 0u;
    uint32_t tileCfg = 0u;
    uint32_t vpDim = 0u;
    uint32_t surfPitch = 0u;
    uint32_t vpStart = 0u;
    uint32_t frameCnt = 0u;

    const bool allRead =
        rdna4lr_rd2(ctx, DCN41_HUBPREQ_DCSURF_FLIP_CONTROL(hubp), &flipCtl) &&
        rdna4lr_rd2(ctx, DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE(hubp), &earliestLo) &&
        rdna4lr_rd2(ctx, DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE_HIGH(hubp), &earliestHi) &&
        rdna4lr_rd2(ctx, DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS(hubp), &primaryLo) &&
        rdna4lr_rd2(ctx, DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH(hubp), &primaryHi) &&
        rdna4lr_rd2(ctx, RDNA4LR_OFF_SURF_CONFIG + hubpOff, &surfCfg) &&
        rdna4lr_rd2(ctx, RDNA4LR_OFF_TILING_CONFIG + hubpOff, &tileCfg) &&
        rdna4lr_rd2(ctx, RDNA4LR_OFF_VIEWPORT_DIM + hubpOff, &vpDim) &&
        rdna4lr_rd2(ctx, RDNA4LR_OFF_SURF_PITCH + hubpOff, &surfPitch) &&
        rdna4lr_rd2(ctx, RDNA4LR_OFF_VIEWPORT_START + hubpOff, &vpStart) &&
        (dcn41_otg_get_frame_count(hw, out->lit_otg, &frameCnt) == DCN41_OK);

    if (!allRead) {
        return 0u;
    }

    const uint64_t eHiMasked = static_cast<uint64_t>(
        earliestHi & DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE_HIGH__SURFACE_EARLIEST_INUSE_ADDRESS_HIGH_MASK);
    const uint64_t pHiMasked = static_cast<uint64_t>(
        primaryHi & DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH__PRIMARY_SURFACE_ADDRESS_HIGH_MASK);

    out->pending = (flipCtl & DCN41_HUBPREQ_DCSURF_FLIP_CONTROL__SURFACE_FLIP_PENDING_MASK) ? 1u : 0u;
    out->earliest = (eHiMasked << 32) | static_cast<uint64_t>(earliestLo);
    out->primary = (pHiMasked << 32) | static_cast<uint64_t>(primaryLo);
    out->fmt = surfCfg & 0x7Fu;
    out->sw_mode = tileCfg & 0x1Fu;
    out->vp_w = vpDim & 0xFFFFu;
    out->vp_h = (vpDim >> 16) & 0xFFFFu;
    out->vp_x = vpStart & 0xFFFFu;
    out->vp_y = (vpStart >> 16) & 0xFFFFu;
    out->pitch_px = (surfPitch & 0xFFFFu) + 1u;
    out->frame_count = frameCnt;
    out->dcn_ok = 1u;
    return 1u;
}

#endif // GARNET_DCN_LIVERASTER_H
