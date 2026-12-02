// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GFX12 image and sampler shader resource descriptor (SRD) bitfield encoders
// derived from AMD RDNA4 ISA specifications and MIT-licensed Mesa GFX12
// descriptor definitions.

#pragma once

#include <stdint.h>

#include "gfx12_formats.h"

enum Gfx12SwizzleMode : uint32_t {
    kGfx12SwizzleLinear = 0u,
    kGfx12Swizzle256B2D = 1u,
    kGfx12Swizzle4KB2D  = 2u,
    kGfx12Swizzle64KB2D = 3u,
    kGfx12Swizzle256KB2D = 4u,
};

enum Gfx12ImgType : uint32_t {
    kGfx12ImgType1D      = 8u,
    kGfx12ImgType2D      = 9u,
    kGfx12ImgType3D      = 10u,
    kGfx12ImgTypeCube    = 11u,
    kGfx12ImgType1DArray = 12u,
    kGfx12ImgType2DArray = 13u,
};

enum Gfx12WrapMode : uint32_t {
    kGfx12WrapRepeat            = 0u,
    kGfx12WrapMirror            = 1u,
    kGfx12WrapClampLastTexel    = 2u,
    kGfx12WrapMirrorOnceLast    = 3u,
    kGfx12WrapClampHalfBorder   = 4u,
    kGfx12WrapMirrorOnceHalf    = 5u,
    kGfx12WrapClampToEdge       = 2u,
    kGfx12WrapClampToBorder     = 6u,
};

enum Gfx12FilterMode : uint32_t {
    kGfx12FilterPoint  = 0u,
    kGfx12FilterLinear = 1u,
};

enum Gfx12MipFilterMode : uint32_t {
    kGfx12MipFilterNone   = 0u,
    kGfx12MipFilterPoint  = 1u,
    kGfx12MipFilterLinear = 2u,
};

struct Gfx12ImageDesc {
    uint64_t gpuAddress;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t pitchTexels;
    uint32_t format;
    uint32_t type;
    uint32_t swizzleMode;
    uint32_t baseLevel;
    uint32_t numLevels;
    uint32_t baseArray;
    uint32_t dstSel[4];
};

struct Gfx12SamplerDesc {
    uint32_t clampX;
    uint32_t clampY;
    uint32_t clampZ;
    uint32_t magFilter;
    uint32_t minFilter;
    uint32_t mipFilter;
    uint32_t unnormalizedCoords;
    float    minLod;
    float    maxLod;
};

static inline uint32_t gfx12Fixed4_8(float v) {
    if (v <= 0.0f) return 0u;
    if (v >= 17.0f) return 17u * 256u;
    const uint32_t scaled = static_cast<uint32_t>(v * 256.0f + 0.5f);
    return scaled > (17u * 256u) ? (17u * 256u) : scaled;
}

static inline void gfx12MakeImageDescriptor(const Gfx12ImageDesc *desc, uint32_t out[8]) {
    if (!desc || !out) return;
    for (int i = 0; i < 8; ++i) out[i] = 0u;

    const uint32_t wMinus1 = (desc->width > 0u) ? (desc->width - 1u) : 0u;
    const uint32_t hMinus1 = (desc->height > 0u) ? (desc->height - 1u) : 0u;
    const uint32_t maxMip = (desc->numLevels > 0u) ? (desc->numLevels - 1u) : 0u;
    const uint32_t lastLevel = (desc->numLevels > 0u)
                                   ? (desc->baseLevel + desc->numLevels - 1u)
                                   : desc->baseLevel;

    // Word 0: BASE_ADDRESS[39:8]
    out[0] = static_cast<uint32_t>(desc->gpuAddress >> 8);

    // Word 1: BASE_ADDRESS_HI[7:0], MAX_MIP[16:12], FORMAT[24:17], BASE_LEVEL[29:25], WIDTH_LO[31:30]
    out[1] = (static_cast<uint32_t>(desc->gpuAddress >> 40) & 0xFFu) |
             ((maxMip & 0x1Fu) << 12) |
             ((desc->format & 0xFFu) << 17) |
             ((desc->baseLevel & 0x1Fu) << 25) |
             ((wMinus1 & 0x3u) << 30);

    // Word 2: WIDTH_HI[13:0], HEIGHT[29:14]
    out[2] = ((wMinus1 >> 2) & 0x3FFFu) |
             ((hMinus1 & 0xFFFFu) << 14);

    // Word 3: DST_SEL_{X,Y,Z,W}[11:0], LAST_LEVEL[19:15], SW_MODE[24:20], TYPE[31:28]
    out[3] = ((desc->dstSel[0] & 0x7u) << 0) |
             ((desc->dstSel[1] & 0x7u) << 3) |
             ((desc->dstSel[2] & 0x7u) << 6) |
             ((desc->dstSel[3] & 0x7u) << 9) |
             ((lastLevel & 0x1Fu) << 15) |
             ((desc->swizzleMode & 0x1Fu) << 20) |
             ((desc->type & 0xFu) << 28);

    // Word 4: linear pitch uses DEPTH[13:0] + PITCH_MSB[15:14]; otherwise DEPTH[13:0] + BASE_ARRAY[29:16].
    if (desc->swizzleMode == kGfx12SwizzleLinear && desc->pitchTexels > 0u) {
        const uint32_t pMinus1 = desc->pitchTexels - 1u;
        out[4] = (pMinus1 & 0x3FFFu) |
                 (((pMinus1 >> 14) & 0x3u) << 14) |
                 ((desc->baseArray & 0x3FFFu) << 16);
    } else {
        const uint32_t dMinus1 = (desc->depth > 0u) ? (desc->depth - 1u) : 0u;
        out[4] = (dMinus1 & 0x3FFFu) |
                 ((desc->baseArray & 0x3FFFu) << 16);
    }

    // Word 5: PERF_MOD[22:20] = 4 (recommended GFX12 default).
    out[5] = (4u << 20);

    // Word 6: MAX_UNCOMPRESSED_BLOCK_SIZE[15] = 1 (uncompressed linear/standard default).
    out[6] = (1u << 15);

    // Word 7: reserved / metadata address high (0 for uncompressed resources).
    out[7] = 0u;
}

static inline void gfx12MakeSamplerDescriptor(const Gfx12SamplerDesc *desc, uint32_t out[4]) {
    if (!desc || !out) return;
    const uint32_t minLod = gfx12Fixed4_8(desc->minLod) & 0x1FFFu;
    const uint32_t maxLod = gfx12Fixed4_8(desc->maxLod) & 0x1FFFu;

    out[0] = ((desc->clampX & 0x7u) << 0) |
             ((desc->clampY & 0x7u) << 3) |
             ((desc->clampZ & 0x7u) << 6) |
             ((desc->unnormalizedCoords ? 1u : 0u) << 15);
    out[1] = minLod | (maxLod << 13);
    out[2] = ((desc->magFilter & 0x3u) << 20) |
             ((desc->minFilter & 0x3u) << 22) |
             ((desc->mipFilter & 0x3u) << 26);
    out[3] = 0u;
}

static inline void gfx12MakeReadSampler(uint32_t out[4]) {
    Gfx12SamplerDesc s {};
    s.clampX = kGfx12WrapClampToEdge;
    s.clampY = kGfx12WrapClampToEdge;
    s.clampZ = kGfx12WrapClampToEdge;
    s.magFilter = kGfx12FilterPoint;
    s.minFilter = kGfx12FilterPoint;
    s.mipFilter = kGfx12MipFilterNone;
    s.unnormalizedCoords = 1u;
    s.minLod = 0.0f;
    s.maxLod = 0.0f;
    gfx12MakeSamplerDescriptor(&s, out);
}
