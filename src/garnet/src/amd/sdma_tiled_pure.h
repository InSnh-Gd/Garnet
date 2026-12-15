// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure GFX12 / SDMA v7.0 COPY_TILED_SUB_WINDOW (14-dword) packet builder
// and geometry validator for SW_64KB_2D detile pageoff and tile pageon.

#pragma once

#include <stdint.h>

namespace amdgpu {

constexpr uint32_t kSDMA7TiledMaxExtentPx = 16384u;
constexpr uint32_t kSDMA7MallPolicyNT     = 1u; // Non-Temporal MALL policy for transient copies
constexpr uint32_t kSDMA7TiledSwDwords    = 14u;
constexpr uint32_t kSDMA7Sw64k2d          = 3u; // ADDR3_SW_64KB_2D
constexpr uint64_t kSDMA7Tiled64kAlign    = 65536ull;

struct SDMATiledSubWindowOp {
    uint64_t tiled_mc              = 0ull; // 64 KiB-aligned base of tiled VRAM surface
    uint64_t linear_mc             = 0ull; // Linear GART/VRAM strip base address
    uint32_t tiled_x               = 0u;   // Sub-window X origin in pixels
    uint32_t tiled_y               = 0u;   // Sub-window Y origin in pixels
    uint32_t tiled_width           = 0u;   // Logical tiled surface width in pixels
    uint32_t tiled_height          = 0u;   // Logical tiled surface height in pixels
    uint32_t linear_x              = 0u;   // Linear strip X origin in pixels
    uint32_t linear_y              = 0u;   // Linear strip Y origin in pixels
    uint32_t linear_pitch_px       = 0u;   // Linear row pitch in pixels
    uint32_t linear_slice_pitch_px = 0u;   // Linear slice pitch in pixels (>= linear_pitch_px * copy_height)
    uint32_t copy_width            = 0u;   // Sub-window width in pixels
    uint32_t copy_height           = 0u;   // Sub-window height in pixels
    uint8_t  bpe                   = 4u;   // Bytes per element: 1, 2, 4, 8, or 16
    uint8_t  swizzle_mode          = kSDMA7Sw64k2d;
    bool     detile                = true; // true = tiled -> linear (pageoff), false = linear -> tiled (pageon)
    bool     dcc                   = false;
};

inline bool sdma7_bpe_to_element_size(uint8_t bpe, uint32_t *outLog2) {
    if (!outLog2) return false;
    switch (bpe) {
    case 1u:  *outLog2 = 0u; return true;
    case 2u:  *outLog2 = 1u; return true;
    case 4u:  *outLog2 = 2u; return true;
    case 8u:  *outLog2 = 3u; return true;
    case 16u: *outLog2 = 4u; return true;
    default:  return false;
    }
}

// Encodes a 14-dword GFX12 / SDMA v7.0 COPY_TILED_SUB_WINDOW packet (uncompressed, dcc=false).
// Bit layout matches Mesa ac_emit_sdma_copy_tiled_sub_window for SDMA_7_0.
inline bool build_sdma7_tiled_sub_window_pkt(const SDMATiledSubWindowOp &op,
                                             uint32_t outPkt[kSDMA7TiledSwDwords]) {
    if (!outPkt) return false;
    if (op.dcc) return false; // 15-dword GFX12 DCC metadata config is not enabled in linear/2D-only path
    if (op.swizzle_mode != kSDMA7Sw64k2d) return false;

    uint32_t elSize = 0u;
    if (!sdma7_bpe_to_element_size(op.bpe, &elSize)) return false;

    if (op.tiled_mc == 0ull || op.linear_mc == 0ull) return false;
    if ((op.tiled_mc & (kSDMA7Tiled64kAlign - 1ull)) != 0ull) return false;
    if ((op.linear_mc & 3ull) != 0ull) return false;

    if (op.tiled_width == 0u || op.tiled_height == 0u ||
        op.tiled_width > kSDMA7TiledMaxExtentPx || op.tiled_height > kSDMA7TiledMaxExtentPx) {
        return false;
    }
    if (op.copy_width == 0u || op.copy_height == 0u ||
        op.copy_width > kSDMA7TiledMaxExtentPx || op.copy_height > kSDMA7TiledMaxExtentPx) {
        return false;
    }
    if (op.tiled_x >= op.tiled_width || op.tiled_y >= op.tiled_height ||
        op.copy_width > op.tiled_width - op.tiled_x ||
        op.copy_height > op.tiled_height - op.tiled_y) {
        return false;
    }

    const uint32_t pitchAlign = (op.bpe < 4u) ? (4u / op.bpe) : 1u;
    if (op.linear_pitch_px == 0u || op.linear_pitch_px > 65536u ||
        (op.linear_pitch_px % pitchAlign) != 0u) {
        return false;
    }
    if (op.linear_x >= op.linear_pitch_px || op.copy_width > op.linear_pitch_px - op.linear_x) {
        return false;
    }
    const uint64_t minSlicePx = static_cast<uint64_t>(op.linear_pitch_px) *
                                static_cast<uint64_t>(op.linear_y + op.copy_height);
    if (op.linear_slice_pitch_px == 0u || op.linear_slice_pitch_px > (1u << 28) ||
        static_cast<uint64_t>(op.linear_slice_pitch_px) < minSlicePx) {
        return false;
    }

    // DW0: OP=COPY(1), SUB_OP=COPY_TILED_SUB_WINDOW(5), DETILE[31], DCC[19]=0, CPV=0 on SDMA 7.0
    outPkt[0] = (1u & 0xFFu) | ((5u & 0xFFu) << 8) | (op.detile ? (1u << 31) : 0u);
    outPkt[1] = static_cast<uint32_t>(op.tiled_mc & 0xFFFFFFFFull);
    outPkt[2] = static_cast<uint32_t>(op.tiled_mc >> 32);
    outPkt[3] = (op.tiled_x & 0x3FFFu) | ((op.tiled_y & 0x3FFFu) << 16);
    // DW4: tiled_z=0 | (tiled_width - 1) << 16
    outPkt[4] = ((op.tiled_width - 1u) & 0x3FFFu) << 16;
    // DW5: (tiled_height - 1) | (tiled_depth - 1 = 0) << 16
    outPkt[5] = (op.tiled_height - 1u) & 0x3FFFu;
    // DW6: element_size[2:0] | swizzle_mode[7:3] | (mip_max - 1 = 0)[19:16] | mip_id(0)[27:24]
    outPkt[6] = (elSize & 0x7u) | ((static_cast<uint32_t>(op.swizzle_mode) & 0x1Fu) << 3);
    outPkt[7] = static_cast<uint32_t>(op.linear_mc & 0xFFFFFFFFull);
    outPkt[8] = static_cast<uint32_t>(op.linear_mc >> 32);
    outPkt[9] = (op.linear_x & 0x3FFFu) | ((op.linear_y & 0x3FFFu) << 16);
    // DW10: linear_z=0 | (linear_pitch_px - 1) << 16
    outPkt[10] = ((op.linear_pitch_px - 1u) & 0xFFFFu) << 16;
    // DW11: linear_slice_pitch_px - 1
    outPkt[11] = (op.linear_slice_pitch_px - 1u) & 0x0FFFFFFFu;
    // DW12: (copy_width - 1) | (copy_height - 1) << 16
    outPkt[12] = ((op.copy_width - 1u) & 0x3FFFu) | (((op.copy_height - 1u) & 0x3FFFu) << 16);
    // DW13: (depth - 1 = 0) | LINEAR_MALL_POLICY[21:20]=NT | TILED_MALL_POLICY[29:28]=NT
    outPkt[13] = ((kSDMA7MallPolicyNT & 0x3u) << 20) | ((kSDMA7MallPolicyNT & 0x3u) << 28);
    return true;
}

} // namespace amdgpu
