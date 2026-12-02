// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_SCANOUT_VERIFY_PURE_H
#define GARNET_DCN_SCANOUT_VERIFY_PURE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4_DPG_VERIFY_CELLS     16u
#define RDNA4_DPG_VERIFY_SAMPLES   (RDNA4_DPG_VERIFY_CELLS * RDNA4_DPG_VERIFY_CELLS)
#define RDNA4_DPG_VERIFY_MAP_WORDS 4u
#define RDNA4_DPG_VERIFY_FIRST     8u
#define RDNA4_DPG_VERIFY_BUDGET    48u

static inline int rdna4_dpg_verify_due(uint64_t curToken, uint64_t prevToken, uint32_t completedRuns) {
    if (completedRuns >= RDNA4_DPG_VERIFY_BUDGET) {
        return 0;
    }
    return (completedRuns == 0u || curToken != prevToken) ? 1 : 0;
}

static inline void rdna4_dpg_verify_map_set(uint64_t *bitmap, uint32_t idx) {
    if (!bitmap || idx >= RDNA4_DPG_VERIFY_SAMPLES) {
        return;
    }
    const uint32_t wordIdx = idx / 64u;
    const uint32_t bitPos = idx % 64u;
    bitmap[wordIdx] |= (UINT64_C(1) << bitPos);
}

static inline int rdna4_dpg_verify_map_get(const uint64_t *bitmap, uint32_t idx) {
    if (!bitmap || idx >= RDNA4_DPG_VERIFY_SAMPLES) {
        return 0;
    }
    const uint32_t wordIdx = idx / 64u;
    const uint32_t bitPos = idx % 64u;
    return (bitmap[wordIdx] & (UINT64_C(1) << bitPos)) ? 1 : 0;
}

static inline uint32_t rdna4_dpg_cell16(uint32_t px, uint32_t py, uint32_t spanW, uint32_t spanH) {
    if (spanW == 0u || spanH == 0u) {
        return 0u;
    }
    const uint64_t gridN = (uint64_t)RDNA4_DPG_VERIFY_CELLS;
    uint64_t col = ((uint64_t)px * gridN) / (uint64_t)spanW;
    uint64_t row = ((uint64_t)py * gridN) / (uint64_t)spanH;
    if (col >= gridN) {
        col = gridN - 1u;
    }
    if (row >= gridN) {
        row = gridN - 1u;
    }
    return (uint32_t)(row * gridN + col);
}

static inline void rdna4_dpg_cell16_centre(uint32_t col,
                                           uint32_t row,
                                           uint32_t spanW,
                                           uint32_t spanH,
                                           uint32_t *outX,
                                           uint32_t *outY) {
    const uint64_t denom = (uint64_t)(RDNA4_DPG_VERIFY_CELLS * 2u);
    uint64_t sx = ((uint64_t)(col * 2u + 1u) * (uint64_t)spanW) / denom;
    uint64_t sy = ((uint64_t)(row * 2u + 1u) * (uint64_t)spanH) / denom;
    if (spanW != 0u && sx >= spanW) {
        sx = (uint64_t)(spanW - 1u);
    }
    if (spanH != 0u && sy >= spanH) {
        sy = (uint64_t)(spanH - 1u);
    }
    if (outX) {
        *outX = (uint32_t)sx;
    }
    if (outY) {
        *outY = (uint32_t)sy;
    }
}

#ifdef __cplusplus
}
#endif

#endif // GARNET_DCN_SCANOUT_VERIFY_PURE_H
