// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_display_pipe_pure.h: Pure DCN 4.01 pipe topology and pixel-format helpers
// shared across DisplayPipe, primary cursor, and multi-head runtime modules.
#pragma once

#include <stdint.h>

namespace rdna4dcn {

constexpr uint32_t kFmtArgb8888    = 8u;
constexpr uint32_t kFmtArgb2101010 = 10u;

// Resolve primary HUBP index feeding `otg` from ODM<otg>_OPTC_DATA_SOURCE_SELECT.
// Returns `otg` (1:1 fallback) when register is unprogrammed (0) or unreadable (0xFFFFFFFF);
// returns 0xFFFFFFFFu when explicitly disconnected (0xF) or out of range.
constexpr uint32_t resolve_hubp_from_optc_src_sel(uint32_t otg, uint32_t srcSel, uint32_t numPipes = 4u) {
    if (otg >= numPipes) return 0xFFFFFFFFu;
    if (srcSel == 0u || srcSel == 0xFFFFFFFFu) return otg;
    const uint32_t seg0 = (srcSel >> 16) & 0x0Fu;
    if (seg0 == 0x0Fu || seg0 >= numPipes) return 0xFFFFFFFFu;
    return seg0;
}

// Resolve all unique HUBP/CNVC pipe indices feeding `otg` (1:1, cross-mapped, or ODM combine).
inline uint32_t resolve_hubps_from_optc_src_sel(uint32_t otg, uint32_t srcSel,
                                                uint32_t pipesOut[4], uint32_t numPipes = 4u) {
    if (!pipesOut || otg >= numPipes || numPipes > 4u) return 0u;
    if (srcSel == 0u || srcSel == 0xFFFFFFFFu) {
        pipesOut[0] = otg;
        return 1u;
    }
    const uint32_t segCountMinus1 = srcSel & 3u;
    uint32_t count = 0u;
    for (uint32_t s = 0u; s <= segCountMinus1; ++s) {
        const uint32_t p = (srcSel >> (16u + s * 4u)) & 0x0Fu;
        if (p == 0x0Fu || p >= numPipes) continue;
        bool seen = false;
        for (uint32_t k = 0u; k < count; ++k) {
            if (pipesOut[k] == p) {
                seen = true;
                break;
            }
        }
        if (!seen && count < 4u) pipesOut[count++] = p;
    }
    return count;
}

// Require HUBP_DCSURF_SURFACE_CONFIG and CNVC_CFG0_CNVC_SURFACE_PIXEL_FORMAT to agree.
// Returns 0 (fail-closed) when either register is unreadable, zero, or mismatched.
constexpr uint32_t resolve_pipe_plane_format(uint32_t hubpSurfCfg, uint32_t cnvcPixFmt) {
    if (hubpSurfCfg == 0xFFFFFFFFu || cnvcPixFmt == 0xFFFFFFFFu) return 0u;
    const uint32_t hubpFmt = hubpSurfCfg & 0x7Fu;
    const uint32_t cnvcFmt = cnvcPixFmt & 0x17Fu;
    if (hubpFmt == 0u) return 0u;
    if (hubpFmt == cnvcFmt) return hubpFmt;
    // DCN 4.01 ABGR16161616F programs HUBP=24 (64-bit FP16 + HUBPRET R/B crossbar)
    // paired with CNVC=25 (ABGR16161616F).
    if (hubpFmt == 24u && cnvcFmt == 25u) return 25u;
    return 0u;
}

// Require every active pipe feeding an OTG (including ODM combine partners) to agree on
// HUBP/CNVC pixel format; returns 0 (fail-closed) on any mismatch.
inline uint32_t resolve_otg_plane_format(const uint32_t *hubpSurfCfgs,
                                         const uint32_t *cnvcPixFmts,
                                         uint32_t pipeCount) {
    if (!hubpSurfCfgs || !cnvcPixFmts || pipeCount == 0u || pipeCount > 4u) return 0u;
    const uint32_t fmt0 = resolve_pipe_plane_format(hubpSurfCfgs[0], cnvcPixFmts[0]);
    if (fmt0 == 0u) return 0u;
    for (uint32_t i = 1u; i < pipeCount; ++i) {
        if (resolve_pipe_plane_format(hubpSurfCfgs[i], cnvcPixFmts[i]) != fmt0) return 0u;
    }
    return fmt0;
}

constexpr uint64_t refresh_mhz(uint64_t pixelClkHz, uint32_t hTotalPx, uint32_t vTotalPx) {
    if (pixelClkHz == 0ULL || hTotalPx == 0u || vTotalPx == 0u) {
        return 0ULL;
    }
    const uint64_t pixelsPerFrame = static_cast<uint64_t>(hTotalPx) * static_cast<uint64_t>(vTotalPx);
    return (pixelClkHz * 1000ULL) / pixelsPerFrame;
}

// Validate that a HUBP pipe's live swizzle mode and GFX12 Inline DCC state are admitted
// for zero-copy VRAM scanout flips (SW_LINEAR=0 with DCC off, or SW_64KB_2D=3 with DCC
// off/on), matching the ODM combine partner's `refSw` and `refDcc`.
constexpr bool pipe_geom_swizzle_compatible(uint32_t sw, uint32_t refSw,
                                            bool dcc, bool refDcc) {
    if (sw != refSw || dcc != refDcc) return false;
    return (sw == 0u && !dcc) || (sw == 3u);
}

// 6 DML surface cache slots per display:
//   [0] = 4-BPP SW_LINEAR,  [1] = 4-BPP SW_64KB_2D, [2] = 4-BPP SW_64KB_2D + DCC
//   [3] = 8-BPP SW_LINEAR,  [4] = 8-BPP SW_64KB_2D, [5] = 8-BPP SW_64KB_2D + DCC
constexpr uint32_t kPipeDmlSlotCount = 6u;

constexpr uint32_t pipe_dml_surface_slot(uint8_t bpp, uint8_t sw, bool dcc) {
    const uint32_t bppOff = (bpp == 8u) ? 3u : 0u;
    if (sw != 3u) return bppOff;
    return bppOff + (dcc ? 2u : 1u);
}

constexpr uint8_t pipe_dml_slot_bit(uint8_t bpp, uint8_t sw, bool dcc) {
    return static_cast<uint8_t>(1u << pipe_dml_surface_slot(bpp, sw, dcc));
}

// Return scanout bytes-per-pixel from HUBP_DCSURF_SURFACE_CONFIG (24 = 64-bit FP16)
// or CNVC_SURFACE_PIXEL_FORMAT (25 = ABGR16161616F).
constexpr uint8_t pipe_bpp_from_surf_cfg(uint32_t hubpSurfCfg) {
    return ((hubpSurfCfg & 0x7Fu) == 24u) ? 8u : 4u;
}

constexpr uint8_t pipe_bpp_from_cnvc_fmt(uint32_t cnvcFmt) {
    return (cnvcFmt == 25u) ? 8u : 4u;
}

// DCN 4.01 SW_64KB_2D changes BlockHeight256Bytes/SwathHeight/DLG/TTU between 4-BPP
// (swathHeight=3, 8 rows) and 8-BPP (swathHeight=2, 4 rows), so BPP transitions MUST
// fetch and atomically apply the matching DML snapshot even when sw/dcc/vmid stay unchanged.
constexpr bool pipe_flip_needs_dml_snap(bool swWillChange, bool dccWillChange,
                                        bool vmidWillChange, bool bppWillChange,
                                        bool isRestore) {
    return swWillChange || dccWillChange || vmidWillChange || bppWillChange || isRestore;
}

// Inline DCC MCACHE split locations depend on BPP, so BPP changes while DCC stays on
// must also re-program MCACHEID_CONFIG atomically under OTG_MASTER_UPDATE_LOCK.
constexpr bool pipe_flip_needs_dcc_mcache_update(bool dccWillChange, bool effDcc,
                                                 bool bppWillChange, bool isRestore) {
    return dccWillChange || (effDcc && bppWillChange) || isRestore;
}

} // namespace rdna4dcn
