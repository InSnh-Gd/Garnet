// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_SCANOUT_COPY_H
#define GARNET_DCN_SCANOUT_COPY_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4_SDMA_COPY_MAX_BYTES 0x00400000u
#define RDNA4_TILE_UNIFORM_PIXEL  0xFF00FF00u
#define RDNA4_TILE_PROBE_POISON   0xDEADBEEFu
#define RDNA4_TILE_SS_ROWS        10u
#define RDNA4_TILE_SS_COLS        5u
#define RDNA4_TILE_SS_GRID        64u

enum {
    kScanGeomOk = 0,
    kScanGeomNoFramebuffer = 1,
    kScanGeomDepth = 2,
    kScanGeomOutsideBar0 = 3,
    kScanGeomNotConsole = 4,
    kScanGeomShape = 5,
    kScanGeomAlign = 6,
};

enum {
    kScanPlanOk = 0,
    kScanPlanGeom = 1,
    kScanPlanSrcRange = 2,
    kScanPlanOverlap = 3,
    kScanPlanStride = 4,
    kScanPlanEmpty = 5,
    kScanPlanTooManyRows = 6,
    kScanPlanRowBytes = 7,
};

enum {
    kScanTiledOk = 0,
    kScanTiledGeom = 1,
    kScanTiledSrcRange = 2,
    kScanTiledOverlap = 3,
    kScanTiledShape = 4,
    kScanTiledEmpty = 5,
    kScanTiledSwizzle = 6,
    kScanTiledDstRange = 7,
    kScanTiledAlign = 8,
    kScanTiledField = 9,
};

typedef struct RDNA4ScanoutGeom {
    uint64_t fbPhys;
    uint64_t fbLen;
    uint32_t width;
    uint32_t height;
    uint32_t rowBytes;
    uint32_t depth;
    uint64_t bar0Phys;
    uint64_t bar0Size;
    uint64_t vramBase;
    uint64_t vramSize;
} RDNA4ScanoutGeom;

typedef struct RDNA4ScanoutPlan {
    uint64_t fbOff;
    uint64_t srcOff;
    uint32_t srcStride;
    uint32_t srcX;
    uint32_t srcY;
    uint32_t dstX;
    uint32_t dstY;
    uint32_t w;
    uint32_t h;
    uint32_t rowBytes;
} RDNA4ScanoutPlan;

typedef struct RDNA4ScanoutTiledPlan {
    uint64_t fbOff;
    uint64_t srcOff;
    uint32_t surfW;
    uint32_t surfH;
    uint32_t swizzle;
    uint32_t elementLog2;
    uint32_t srcX;
    uint32_t srcY;
    uint32_t dstX;
    uint32_t dstY;
    uint32_t linPitch;
    uint32_t linSlice;
    uint32_t w;
    uint32_t h;
} RDNA4ScanoutTiledPlan;

static inline uint32_t rdna4_live_dim(uint32_t observed, uint32_t fallbackVal) {
    return (observed != 0u && observed <= 16384u) ? observed : fallbackVal;
}

static inline uint32_t rdna4_scanout_geom_check(const RDNA4ScanoutGeom *geom, uint64_t *fbOffOut) {
    if (fbOffOut) {
        *fbOffOut = 0ULL;
    }
    if (!geom || geom->fbPhys == 0ULL || geom->fbLen == 0ULL) {
        return kScanGeomNoFramebuffer;
    }
    if (geom->depth != 32u) {
        return kScanGeomDepth;
    }
    if (((geom->fbPhys | geom->fbLen | geom->rowBytes) & 3ULL) != 0ULL) {
        return kScanGeomAlign;
    }
    if (geom->bar0Phys == 0ULL || geom->bar0Size == 0ULL || geom->bar0Size > (~0ULL - geom->bar0Phys)) {
        return kScanGeomOutsideBar0;
    }
    if (geom->fbPhys < geom->bar0Phys) {
        return kScanGeomOutsideBar0;
    }

    const uint64_t relOff = geom->fbPhys - geom->bar0Phys;
    if (relOff > geom->bar0Size || geom->fbLen > (geom->bar0Size - relOff)) {
        return kScanGeomOutsideBar0;
    }
    if (geom->vramSize != 0ULL && (relOff > geom->vramSize || geom->fbLen > (geom->vramSize - relOff))) {
        return kScanGeomOutsideBar0;
    }
    if (relOff > geom->vramBase || geom->fbLen > (geom->vramBase - relOff)) {
        return kScanGeomNotConsole;
    }
    if (geom->width == 0u || geom->height == 0u || geom->rowBytes == 0u) {
        return kScanGeomShape;
    }
    if ((uint64_t)geom->width * 4ULL > geom->rowBytes) {
        return kScanGeomShape;
    }
    if ((uint64_t)geom->rowBytes * (uint64_t)geom->height > geom->fbLen) {
        return kScanGeomShape;
    }
    if (fbOffOut) {
        *fbOffOut = relOff;
    }
    return kScanGeomOk;
}

static inline uint64_t rdna4_scanout_row_src(const RDNA4ScanoutPlan *plan, uint32_t rowIdx) {
    return plan->srcOff + (uint64_t)(plan->srcY + rowIdx) * (uint64_t)plan->srcStride + (uint64_t)plan->srcX * 4ULL;
}

static inline uint64_t rdna4_scanout_row_dst(const RDNA4ScanoutPlan *plan, uint32_t fbStrideBytes, uint32_t rowIdx) {
    return plan->fbOff + (uint64_t)(plan->dstY + rowIdx) * (uint64_t)fbStrideBytes + (uint64_t)plan->dstX * 4ULL;
}

static inline int rdna4_scanout_row_dst_ok(uint64_t fbBaseOff, uint64_t fbByteLen, uint64_t dstOff, uint64_t copyBytes) {
    if (copyBytes == 0ULL || dstOff < fbBaseOff) {
        return 0;
    }
    const uint64_t delta = dstOff - fbBaseOff;
    return (delta <= fbByteLen && copyBytes <= (fbByteLen - delta)) ? 1 : 0;
}

static inline uint32_t rdna4_scanout_plan_rows(const RDNA4ScanoutGeom *geom,
                                               uint64_t srcOff,
                                               uint64_t srcLen,
                                               uint32_t srcW,
                                               uint32_t srcH,
                                               uint32_t srcPitch,
                                               uint32_t srcX,
                                               uint32_t srcY,
                                               uint32_t dstX,
                                               uint32_t dstY,
                                               uint32_t copyW,
                                               uint32_t copyH,
                                               uint32_t rowLimit,
                                               RDNA4ScanoutPlan *planOut) {
    if (!planOut) {
        return kScanPlanGeom;
    }
    memset(planOut, 0, sizeof(*planOut));

    uint64_t fbOff = 0ULL;
    if (rdna4_scanout_geom_check(geom, &fbOff) != kScanGeomOk) {
        return kScanPlanGeom;
    }
    if (srcLen == 0ULL || (srcOff & 3ULL) != 0ULL || srcOff > geom->vramSize || srcLen > (geom->vramSize - srcOff)) {
        return kScanPlanSrcRange;
    }
    if (srcOff < (fbOff + geom->fbLen) && fbOff < (srcOff + srcLen)) {
        return kScanPlanOverlap;
    }
    if (srcW == 0u || srcH == 0u || srcPitch == 0u || (srcPitch & 3u) != 0u || ((uint64_t)srcW * 4ULL) > srcPitch) {
        return kScanPlanStride;
    }
    const uint64_t minSrcBytes = (uint64_t)(srcH - 1u) * (uint64_t)srcPitch + (uint64_t)srcW * 4ULL;
    if (minSrcBytes > srcLen) {
        return kScanPlanStride;
    }

    if (srcX >= srcW || srcY >= srcH || dstX >= geom->width || dstY >= geom->height) {
        return kScanPlanEmpty;
    }
    const uint32_t maxSrcW = srcW - srcX;
    const uint32_t maxSrcH = srcH - srcY;
    const uint32_t maxDstW = geom->width - dstX;
    const uint32_t maxDstH = geom->height - dstY;
    if (copyW > maxSrcW) copyW = maxSrcW;
    if (copyH > maxSrcH) copyH = maxSrcH;
    if (copyW > maxDstW) copyW = maxDstW;
    if (copyH > maxDstH) copyH = maxDstH;
    if (copyW == 0u || copyH == 0u) {
        return kScanPlanEmpty;
    }
    if (copyH > rowLimit) {
        return kScanPlanTooManyRows;
    }
    const uint64_t rowLen = (uint64_t)copyW * 4ULL;
    if (rowLen > RDNA4_SDMA_COPY_MAX_BYTES) {
        return kScanPlanRowBytes;
    }

    planOut->fbOff = fbOff;
    planOut->srcOff = srcOff;
    planOut->srcStride = srcPitch;
    planOut->srcX = srcX;
    planOut->srcY = srcY;
    planOut->dstX = dstX;
    planOut->dstY = dstY;
    planOut->w = copyW;
    planOut->h = copyH;
    planOut->rowBytes = (uint32_t)rowLen;

    for (uint32_t row = 0u; row < copyH; ++row) {
        if (!rdna4_scanout_row_dst_ok(fbOff, geom->fbLen, rdna4_scanout_row_dst(planOut, geom->rowBytes, row), planOut->rowBytes)) {
            return kScanPlanEmpty;
        }
        if ((rdna4_scanout_row_src(planOut, row) + planOut->rowBytes) > (srcOff + srcLen)) {
            return kScanPlanStride;
        }
    }
    return kScanPlanOk;
}

// GFX12 ADDR3_64KB_2D 4-BPE byte offset within a 128x128-element 64 KiB tile block.
// Bits 2..7 interleave X first (X0,Y0,X1,Y1,X2,Y2); bits 8..15 interleave Y first (Y3,X3..Y6,X6).
static inline uint64_t rdna4_addr3_64kb_2d_off_4bpe(uint32_t xPos, uint32_t yPos, uint32_t pitchPixels) {
    const uint32_t bx = xPos & 0x7Fu;
    const uint32_t by = yPos & 0x7Fu;
    uint32_t intra = 0u;
    uint32_t bit = 0u;
    for (bit = 0u; bit < 3u; ++bit) {
        intra |= ((bx >> bit) & 1u) << (2u + bit * 2u);
        intra |= ((by >> bit) & 1u) << (3u + bit * 2u);
    }
    for (bit = 3u; bit < 7u; ++bit) {
        intra |= ((by >> bit) & 1u) << (2u + bit * 2u);
        intra |= ((bx >> bit) & 1u) << (3u + bit * 2u);
    }
    const uint64_t tilesWide = (uint64_t)((pitchPixels + 127u) >> 7);
    const uint64_t tileIdx = (uint64_t)(yPos >> 7) * tilesWide + (uint64_t)(xPos >> 7);
    return tileIdx * 65536ULL + (uint64_t)intra;
}

static inline uint64_t rdna4_addr3_64kb_2d_bytes_4bpe(uint32_t surfW, uint32_t surfH) {
    const uint64_t tilesX = (uint64_t)((surfW + 127u) >> 7);
    const uint64_t tilesY = (uint64_t)((surfH + 127u) >> 7);
    return tilesX * tilesY * 65536ULL;
}

static inline int rdna4_scanout_tiled_dst_ok(const RDNA4ScanoutTiledPlan *plan, uint64_t dstBufLen) {
    if (!plan || plan->w == 0u || plan->h == 0u || plan->linPitch == 0u) {
        return 0;
    }
    if (((uint64_t)plan->dstX + (uint64_t)plan->w) > (uint64_t)plan->linPitch) {
        return 0;
    }
    const uint64_t firstByte = ((uint64_t)plan->dstY * (uint64_t)plan->linPitch + (uint64_t)plan->dstX) * 4ULL;
    const uint64_t endByte =
        ((uint64_t)(plan->dstY + plan->h - 1u) * (uint64_t)plan->linPitch + (uint64_t)plan->dstX + (uint64_t)plan->w) * 4ULL;
    return (endByte > firstByte && endByte <= dstBufLen) ? 1 : 0;
}

static inline uint32_t rdna4_scanout_flip_dst_check(const RDNA4ScanoutGeom *geom,
                                                    uint64_t backOff,
                                                    uint64_t backLen,
                                                    uint64_t targetOff,
                                                    uint64_t *targetLenOut) {
    if (targetLenOut) {
        *targetLenOut = 0ULL;
    }
    uint64_t consoleOff = 0ULL;
    const uint32_t geomRc = rdna4_scanout_geom_check(geom, &consoleOff);
    if (geomRc != kScanGeomOk) {
        return geomRc;
    }
    if (targetOff == consoleOff) {
        if (targetLenOut) {
            *targetLenOut = geom->fbLen;
        }
        return kScanGeomOk;
    }
    if (targetOff != backOff || backLen == 0ULL) {
        return kScanGeomNotConsole;
    }
    if ((backOff & 0xFFFFULL) != 0ULL || (backLen & 3ULL) != 0ULL) {
        return kScanGeomAlign;
    }
    if (backOff > geom->bar0Size || backLen > (geom->bar0Size - backOff)) {
        return kScanGeomOutsideBar0;
    }
    if (geom->vramSize != 0ULL && (backOff > geom->vramSize || backLen > (geom->vramSize - backOff))) {
        return kScanGeomOutsideBar0;
    }
    if (backOff < geom->vramBase) {
        return kScanGeomNotConsole;
    }
    if (backOff < (consoleOff + geom->fbLen) && consoleOff < (backOff + backLen)) {
        return kScanGeomNotConsole;
    }
    if ((uint64_t)geom->rowBytes * (uint64_t)geom->height > backLen) {
        return kScanGeomShape;
    }
    if (targetLenOut) {
        *targetLenOut = backLen;
    }
    return kScanGeomOk;
}

static inline uint32_t rdna4_scanout_plan_tiled_common(const RDNA4ScanoutGeom *geom,
                                                       uint64_t consoleOff,
                                                       uint64_t dstOff,
                                                       uint64_t dstLen,
                                                       uint64_t srcOff,
                                                       uint64_t srcLen,
                                                       uint32_t surfW,
                                                       uint32_t surfH,
                                                       uint32_t swizzleMode,
                                                       uint32_t srcX,
                                                       uint32_t srcY,
                                                       uint32_t dstX,
                                                       uint32_t dstY,
                                                       uint32_t copyW,
                                                       uint32_t copyH,
                                                       RDNA4ScanoutTiledPlan *planOut) {
    if (swizzleMode != 3u) {
        return kScanTiledSwizzle;
    }
    if (srcLen == 0ULL || (srcOff & 3ULL) != 0ULL || srcOff > geom->vramSize || srcLen > (geom->vramSize - srcOff)) {
        return kScanTiledSrcRange;
    }
    if ((srcOff & 0xFFFFULL) != 0ULL) {
        return kScanTiledAlign;
    }
    const uint64_t srcEnd = srcOff + srcLen;
    const uint64_t consoleEnd = consoleOff + geom->fbLen;
    const uint64_t dstEnd = dstOff + dstLen;
    if ((srcOff < consoleEnd && consoleOff < srcEnd) ||
        (srcOff < dstEnd && dstOff < srcEnd)) {
        return kScanTiledOverlap;
    }
    if (surfW == 0u || surfH == 0u) {
        return kScanTiledShape;
    }
    if (rdna4_addr3_64kb_2d_bytes_4bpe(surfW, surfH) > srcLen) {
        return kScanTiledSrcRange;
    }

    if (srcX >= surfW || srcY >= surfH || dstX >= geom->width || dstY >= geom->height) {
        return kScanTiledEmpty;
    }
    const uint32_t maxSrcW = surfW - srcX;
    const uint32_t maxSrcH = surfH - srcY;
    const uint32_t maxDstW = geom->width - dstX;
    const uint32_t maxDstH = geom->height - dstY;
    if (copyW > maxSrcW) copyW = maxSrcW;
    if (copyH > maxSrcH) copyH = maxSrcH;
    if (copyW > maxDstW) copyW = maxDstW;
    if (copyH > maxDstH) copyH = maxDstH;
    if (copyW == 0u || copyH == 0u) {
        return kScanTiledEmpty;
    }

    const uint32_t linPitchPx = geom->rowBytes / 4u;
    planOut->fbOff = dstOff;
    planOut->srcOff = srcOff;
    planOut->surfW = surfW;
    planOut->surfH = surfH;
    planOut->swizzle = swizzleMode;
    planOut->elementLog2 = 2u;
    planOut->srcX = srcX;
    planOut->srcY = srcY;
    planOut->dstX = dstX;
    planOut->dstY = dstY;
    planOut->linPitch = linPitchPx;
    planOut->linSlice = (uint32_t)((uint64_t)linPitchPx * (uint64_t)geom->height);
    planOut->w = copyW;
    planOut->h = copyH;

    if (surfW > 0x10000u || surfH > 0x10000u || copyW > 0x10000u || copyH > 0x10000u ||
        linPitchPx == 0u || linPitchPx > 0x10000u ||
        srcX > 0xFFFFu || srcY > 0xFFFFu || dstX > 0xFFFFu || dstY > 0xFFFFu) {
        return kScanTiledField;
    }
    if (!rdna4_scanout_tiled_dst_ok(planOut, dstLen)) {
        return kScanTiledDstRange;
    }
    return kScanTiledOk;
}

static inline uint32_t rdna4_scanout_plan_tiled(const RDNA4ScanoutGeom *geom,
                                                uint64_t srcOff,
                                                uint64_t srcLen,
                                                uint32_t surfW,
                                                uint32_t surfH,
                                                uint32_t swizzleMode,
                                                uint32_t srcX,
                                                uint32_t srcY,
                                                uint32_t dstX,
                                                uint32_t dstY,
                                                uint32_t copyW,
                                                uint32_t copyH,
                                                RDNA4ScanoutTiledPlan *planOut) {
    if (!planOut) {
        return kScanTiledGeom;
    }
    memset(planOut, 0, sizeof(*planOut));
    uint64_t consoleOff = 0ULL;
    if (rdna4_scanout_geom_check(geom, &consoleOff) != kScanGeomOk) {
        return kScanTiledGeom;
    }
    return rdna4_scanout_plan_tiled_common(geom, consoleOff, consoleOff, geom->fbLen,
                                           srcOff, srcLen, surfW, surfH, swizzleMode,
                                           srcX, srcY, dstX, dstY, copyW, copyH, planOut);
}

static inline uint32_t rdna4_scanout_plan_tiled_to(const RDNA4ScanoutGeom *geom,
                                                   uint64_t backOff,
                                                   uint64_t backLen,
                                                   uint64_t targetOff,
                                                   uint64_t srcOff,
                                                   uint64_t srcLen,
                                                   uint32_t surfW,
                                                   uint32_t surfH,
                                                   uint32_t swizzleMode,
                                                   uint32_t srcX,
                                                   uint32_t srcY,
                                                   uint32_t dstX,
                                                   uint32_t dstY,
                                                   uint32_t copyW,
                                                   uint32_t copyH,
                                                   RDNA4ScanoutTiledPlan *planOut) {
    if (!planOut) {
        return kScanTiledGeom;
    }
    memset(planOut, 0, sizeof(*planOut));
    uint64_t consoleOff = 0ULL;
    uint64_t dstLen = 0ULL;
    if (rdna4_scanout_geom_check(geom, &consoleOff) != kScanGeomOk) {
        return kScanTiledGeom;
    }
    if (rdna4_scanout_flip_dst_check(geom, backOff, backLen, targetOff, &dstLen) != kScanGeomOk) {
        return kScanTiledGeom;
    }
    return rdna4_scanout_plan_tiled_common(geom, consoleOff, targetOff, dstLen,
                                           srcOff, srcLen, surfW, surfH, swizzleMode,
                                           srcX, srcY, dstX, dstY, copyW, copyH, planOut);
}

static inline uint32_t rdna4_pc_pixel(uint32_t px, uint32_t py, uint32_t spanW) {
    static const uint32_t kBarRgb[8] = {
        0x00FFFFFFu, 0x00FFFF00u, 0x0000FFFFu, 0x0000FF00u,
        0x00FF00FFu, 0x00FF0000u, 0x000000FFu, 0x00000000u,
    };
    const uint32_t band = (spanW != 0u) ? ((px * 8u) / spanW) : 0u;
    return kBarRgb[band & 7u] | ((py & 0xFFu) << 24);
}

static inline uint32_t rdna4_tile_probe_pixel(uint32_t px, uint32_t py) {
    return ((py & 0xFFFFu) << 16) | (px & 0xFFFFu);
}

static inline uint32_t rdna4_tile_uniform_pixel(uint32_t px, uint32_t py) {
    (void)px;
    (void)py;
    return RDNA4_TILE_UNIFORM_PIXEL;
}

static inline int rdna4_tile_decode(uint32_t rawWord, uint32_t *outX, uint32_t *outY) {
    if (rawWord == RDNA4_TILE_PROBE_POISON) {
        return 0;
    }
    if (outX) {
        *outX = rawWord & 0xFFFFu;
    }
    if (outY) {
        *outY = rawWord >> 16;
    }
    return 1;
}

static inline uint32_t rdna4_client_pixel(uint32_t px, uint32_t py) {
    const uint32_t rgb = (px < 4u) ? 0x00FFFFFFu : ((((py >> 4) & 1u) != 0u) ? 0x0000FF00u : 0x00FF00FFu);
    return rgb | ((px & 0xFFu) << 24);
}

static inline uint32_t rdna4_tile_ss_row(uint32_t idx) {
    static const uint32_t kRows[RDNA4_TILE_SS_ROWS] = {
        0u, 1u, 7u, 8u, 127u, 128u, 1023u, 1024u, 1079u, 1439u,
    };
    return (idx < RDNA4_TILE_SS_ROWS) ? kRows[idx] : 0u;
}

static inline uint32_t rdna4_tile_ss_col(uint32_t idx) {
    static const uint32_t kCols[RDNA4_TILE_SS_COLS] = {
        0u, 127u, 128u, 1919u, 2559u,
    };
    return (idx < RDNA4_TILE_SS_COLS) ? kCols[idx] : 0u;
}

static inline int rdna4_tile_ss_row_of(uint32_t yVal) {
    uint32_t idx = 0u;
    for (idx = 0u; idx < RDNA4_TILE_SS_ROWS; ++idx) {
        if (rdna4_tile_ss_row(idx) == yVal) {
            return 1;
        }
    }
    return 0;
}

static inline int rdna4_tile_ss_col_of(uint32_t xVal) {
    uint32_t idx = 0u;
    for (idx = 0u; idx < RDNA4_TILE_SS_COLS; ++idx) {
        if (rdna4_tile_ss_col(idx) == xVal) {
            return 1;
        }
    }
    return 0;
}

static inline uint32_t rdna4_tile_ss_rows_in(uint32_t heightPx) {
    uint32_t idx = 0u;
    uint32_t total = 0u;
    for (idx = 0u; idx < RDNA4_TILE_SS_ROWS; ++idx) {
        if (rdna4_tile_ss_row(idx) < heightPx) {
            total += 1u;
        }
    }
    return total;
}

static inline uint32_t rdna4_tile_ss_cols_in(uint32_t widthPx) {
    uint32_t idx = 0u;
    uint32_t total = 0u;
    for (idx = 0u; idx < RDNA4_TILE_SS_COLS; ++idx) {
        if (rdna4_tile_ss_col(idx) < widthPx) {
            total += 1u;
        }
    }
    return total;
}

static inline uint32_t rdna4_tile_ss_grid_x(uint32_t gx, uint32_t widthPx) {
    return (uint32_t)(((uint64_t)gx * (uint64_t)widthPx) / RDNA4_TILE_SS_GRID);
}

static inline uint32_t rdna4_tile_ss_grid_y(uint32_t gy, uint32_t heightPx) {
    return (uint32_t)(((uint64_t)gy * (uint64_t)heightPx) / RDNA4_TILE_SS_GRID);
}

static inline uint32_t rdna4_tile_ss_nonrow(uint32_t heightPx, uint32_t ordinal) {
    uint32_t row = 0u;
    for (row = 0u; row < heightPx; ++row) {
        if (rdna4_tile_ss_row_of(row)) {
            continue;
        }
        if (ordinal == 0u) {
            return row;
        }
        ordinal -= 1u;
    }
    return (heightPx != 0u) ? (heightPx - 1u) : 0u;
}

static inline uint64_t rdna4_tile_ss_count(uint32_t widthPx, uint32_t heightPx) {
    if (widthPx == 0u || heightPx == 0u) {
        return 0ULL;
    }
    const uint32_t nRows = rdna4_tile_ss_rows_in(heightPx);
    const uint32_t nCols = rdna4_tile_ss_cols_in(widthPx);
    uint32_t skipGridY = 0u;
    uint32_t skipGridX = 0u;
    uint32_t g = 0u;
    for (g = 0u; g < RDNA4_TILE_SS_GRID; ++g) {
        if (rdna4_tile_ss_row_of(rdna4_tile_ss_grid_y(g, heightPx))) {
            skipGridY += 1u;
        }
        if (rdna4_tile_ss_col_of(rdna4_tile_ss_grid_x(g, widthPx))) {
            skipGridX += 1u;
        }
    }
    const uint64_t rowSamples = (uint64_t)nRows * (uint64_t)widthPx;
    const uint64_t colSamples = (uint64_t)nCols * (uint64_t)(heightPx - nRows);
    const uint64_t gridSamples = (uint64_t)(RDNA4_TILE_SS_GRID - skipGridY) *
                                 (uint64_t)(RDNA4_TILE_SS_GRID - skipGridX);
    return rowSamples + colSamples + gridSamples;
}

static inline int rdna4_tile_ss_at(uint32_t widthPx,
                                   uint32_t heightPx,
                                   uint64_t sampleIdx,
                                   uint32_t *outX,
                                   uint32_t *outY) {
    if (outX) *outX = 0u;
    if (outY) *outY = 0u;
    if (widthPx == 0u || heightPx == 0u) {
        return 0;
    }

    const uint32_t nRows = rdna4_tile_ss_rows_in(heightPx);
    const uint64_t rowSamples = (uint64_t)nRows * (uint64_t)widthPx;
    if (sampleIdx < rowSamples) {
        if (outX) *outX = (uint32_t)(sampleIdx % widthPx);
        if (outY) *outY = rdna4_tile_ss_row((uint32_t)(sampleIdx / widthPx));
        return 1;
    }
    sampleIdx -= rowSamples;

    const uint32_t nCols = rdna4_tile_ss_cols_in(widthPx);
    const uint64_t nonRowsPerCol = (uint64_t)(heightPx - nRows);
    const uint64_t colSamples = (uint64_t)nCols * nonRowsPerCol;
    if (sampleIdx < colSamples) {
        const uint32_t colOrdinal = (nonRowsPerCol != 0ULL) ? (uint32_t)(sampleIdx / nonRowsPerCol) : 0u;
        const uint32_t rowOrdinal = (nonRowsPerCol != 0ULL) ? (uint32_t)(sampleIdx % nonRowsPerCol) : 0u;
        if (outX) *outX = rdna4_tile_ss_col(colOrdinal);
        if (outY) *outY = rdna4_tile_ss_nonrow(heightPx, rowOrdinal);
        return 1;
    }
    sampleIdx -= colSamples;

    uint32_t gy = 0u;
    for (gy = 0u; gy < RDNA4_TILE_SS_GRID; ++gy) {
        const uint32_t yCoord = rdna4_tile_ss_grid_y(gy, heightPx);
        if (rdna4_tile_ss_row_of(yCoord)) {
            continue;
        }
        uint32_t gx = 0u;
        for (gx = 0u; gx < RDNA4_TILE_SS_GRID; ++gx) {
            const uint32_t xCoord = rdna4_tile_ss_grid_x(gx, widthPx);
            if (rdna4_tile_ss_col_of(xCoord)) {
                continue;
            }
            if (sampleIdx == 0ULL) {
                if (outX) *outX = xCoord;
                if (outY) *outY = yCoord;
                return 1;
            }
            sampleIdx -= 1ULL;
        }
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif // GARNET_DCN_SCANOUT_COPY_H
