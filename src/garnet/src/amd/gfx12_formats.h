// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GFX12 surface format identifiers and Metal pixel-format mapping table
// derived from AMD RDNA4 ISA documentation and MIT-licensed Mesa GFX12
// format tables.

#pragma once

#include <stdint.h>

// GFX12 IMG_FORMAT hardware encodings (8-bit field in image SRD word 1 [24:17]).
enum Gfx12ImgFormat : uint32_t {
    kGfx12Fmt_Invalid        = 0x00u,
    kGfx12Fmt_8_UNORM        = 0x01u,
    kGfx12Fmt_8_SNORM        = 0x02u,
    kGfx12Fmt_8_UINT         = 0x05u,
    kGfx12Fmt_8_SINT         = 0x06u,
    kGfx12Fmt_16_UNORM       = 0x07u,
    kGfx12Fmt_16_SNORM       = 0x08u,
    kGfx12Fmt_16_UINT        = 0x0Bu,
    kGfx12Fmt_16_SINT        = 0x0Cu,
    kGfx12Fmt_16_FLOAT       = 0x0Du,
    kGfx12Fmt_8_8_UNORM      = 0x0Eu,
    kGfx12Fmt_8_8_SNORM      = 0x0Fu,
    kGfx12Fmt_8_8_UINT       = 0x12u,
    kGfx12Fmt_8_8_SINT       = 0x13u,
    kGfx12Fmt_32_UINT        = 0x14u,
    kGfx12Fmt_32_SINT        = 0x15u,
    kGfx12Fmt_32_FLOAT       = 0x16u,
    kGfx12Fmt_16_16_UNORM    = 0x17u,
    kGfx12Fmt_16_16_SNORM    = 0x18u,
    kGfx12Fmt_16_16_UINT     = 0x1Bu,
    kGfx12Fmt_16_16_SINT     = 0x1Cu,
    kGfx12Fmt_16_16_FLOAT    = 0x1Du,
    kGfx12Fmt_10_11_11_FLOAT = 0x20u,
    kGfx12Fmt_2_10_10_10_UNORM = 0x24u,
    kGfx12Fmt_8_8_8_8_UNORM  = 0x2Cu,
    kGfx12Fmt_8_8_8_8_SNORM  = 0x2Du,
    kGfx12Fmt_8_8_8_8_UINT   = 0x30u,
    kGfx12Fmt_8_8_8_8_SINT   = 0x31u,
    kGfx12Fmt_8_8_8_8_SRGB   = 0x32u,
    kGfx12Fmt_32_32_UINT     = 0x33u,
    kGfx12Fmt_32_32_SINT     = 0x34u,
    kGfx12Fmt_32_32_FLOAT    = 0x35u,
    kGfx12Fmt_16_16_16_16_UNORM = 0x36u,
    kGfx12Fmt_16_16_16_16_SNORM = 0x37u,
    kGfx12Fmt_16_16_16_16_UINT  = 0x3Au,
    kGfx12Fmt_16_16_16_16_SINT  = 0x3Bu,
    kGfx12Fmt_16_16_16_16_FLOAT = 0x3Cu,
    kGfx12Fmt_32_32_32_32_UINT  = 0x3Du,
    kGfx12Fmt_32_32_32_32_SINT  = 0x3Eu,
    kGfx12Fmt_32_32_32_32_FLOAT = 0x3Fu,
};

// SQ_SEL_* channel swizzle selectors (valid hardware values: 0, 1, 4, 5, 6, 7).
enum Gfx12DstSel : uint32_t {
    kGfx12SelZero = 0u,
    kGfx12SelOne  = 1u,
    kGfx12SelX    = 4u,
    kGfx12SelY    = 5u,
    kGfx12SelZ    = 6u,
    kGfx12SelW    = 7u,
};

struct Gfx12FormatEntry {
    uint32_t metalFormat;
    uint32_t hwFormat;
    uint32_t dstSel[4];
};

// Metal MTLPixelFormat -> GFX12 hardware format + swizzle mapping.
static constexpr Gfx12FormatEntry kGfx12FormatTable[] = {
    {  10u, kGfx12Fmt_8_UNORM,            { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R8Unorm
    {  12u, kGfx12Fmt_8_SNORM,            { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R8Snorm
    {  13u, kGfx12Fmt_8_UINT,             { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R8Uint
    {  14u, kGfx12Fmt_8_SINT,             { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R8Sint
    {  20u, kGfx12Fmt_16_UNORM,           { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R16Unorm
    {  22u, kGfx12Fmt_16_SNORM,           { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R16Snorm
    {  23u, kGfx12Fmt_16_UINT,            { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R16Uint
    {  24u, kGfx12Fmt_16_SINT,            { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R16Sint
    {  25u, kGfx12Fmt_16_FLOAT,           { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R16Float
    {  30u, kGfx12Fmt_8_8_UNORM,          { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG8Unorm
    {  32u, kGfx12Fmt_8_8_SNORM,          { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG8Snorm
    {  33u, kGfx12Fmt_8_8_UINT,           { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG8Uint
    {  34u, kGfx12Fmt_8_8_SINT,           { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG8Sint
    {  53u, kGfx12Fmt_32_UINT,            { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R32Uint
    {  54u, kGfx12Fmt_32_SINT,            { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R32Sint
    {  55u, kGfx12Fmt_32_FLOAT,           { kGfx12SelX, kGfx12SelZero, kGfx12SelZero, kGfx12SelOne } }, // R32Float
    {  60u, kGfx12Fmt_16_16_UNORM,        { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG16Unorm
    {  62u, kGfx12Fmt_16_16_SNORM,        { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG16Snorm
    {  63u, kGfx12Fmt_16_16_UINT,         { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG16Uint
    {  64u, kGfx12Fmt_16_16_SINT,         { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG16Sint
    {  65u, kGfx12Fmt_16_16_FLOAT,        { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG16Float
    {  70u, kGfx12Fmt_8_8_8_8_UNORM,      { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA8Unorm
    {  71u, kGfx12Fmt_8_8_8_8_SRGB,       { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA8Unorm_sRGB
    {  72u, kGfx12Fmt_8_8_8_8_SNORM,      { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA8Snorm
    {  73u, kGfx12Fmt_8_8_8_8_UINT,       { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA8Uint
    {  74u, kGfx12Fmt_8_8_8_8_SINT,       { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA8Sint
    {  80u, kGfx12Fmt_8_8_8_8_UNORM,      { kGfx12SelZ, kGfx12SelY,    kGfx12SelX,    kGfx12SelW   } }, // BGRA8Unorm
    {  81u, kGfx12Fmt_8_8_8_8_SRGB,       { kGfx12SelZ, kGfx12SelY,    kGfx12SelX,    kGfx12SelW   } }, // BGRA8Unorm_sRGB
    {  90u, kGfx12Fmt_2_10_10_10_UNORM,   { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGB10A2Unorm
    {  92u, kGfx12Fmt_10_11_11_FLOAT,     { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelOne } }, // RG11B10Float
    { 103u, kGfx12Fmt_32_32_UINT,         { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG32Uint
    { 104u, kGfx12Fmt_32_32_SINT,         { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG32Sint
    { 105u, kGfx12Fmt_32_32_FLOAT,        { kGfx12SelX, kGfx12SelY,    kGfx12SelZero, kGfx12SelOne } }, // RG32Float
    { 110u, kGfx12Fmt_16_16_16_16_UNORM,  { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA16Unorm
    { 112u, kGfx12Fmt_16_16_16_16_SNORM,  { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA16Snorm
    { 113u, kGfx12Fmt_16_16_16_16_UINT,   { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA16Uint
    { 114u, kGfx12Fmt_16_16_16_16_SINT,   { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA16Sint
    { 115u, kGfx12Fmt_16_16_16_16_FLOAT,  { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA16Float
    { 123u, kGfx12Fmt_32_32_32_32_UINT,   { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA32Uint
    { 124u, kGfx12Fmt_32_32_32_32_SINT,   { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA32Sint
    { 125u, kGfx12Fmt_32_32_32_32_FLOAT,  { kGfx12SelX, kGfx12SelY,    kGfx12SelZ,    kGfx12SelW   } }, // RGBA32Float
};

static inline uint32_t gfx12FormatForMetal(uint32_t metalFormat,
                                           uint32_t *outHwFormat,
                                           uint32_t outDstSel[4]) {
    constexpr unsigned kCount = sizeof(kGfx12FormatTable) / sizeof(kGfx12FormatTable[0]);
    for (unsigned i = 0; i < kCount; ++i) {
        if (kGfx12FormatTable[i].metalFormat == metalFormat) {
            if (outHwFormat) *outHwFormat = kGfx12FormatTable[i].hwFormat;
            if (outDstSel) {
                for (int c = 0; c < 4; ++c) {
                    outDstSel[c] = kGfx12FormatTable[i].dstSel[c];
                }
            }
            return 1u;
        }
    }
    return 0u;
}
