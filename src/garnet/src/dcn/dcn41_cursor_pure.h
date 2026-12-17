#ifndef DCN41_CURSOR_PURE_H
#define DCN41_CURSOR_PURE_H

#include <stdint.h>

namespace rdna4cursor {

constexpr uint32_t kCursorMaxDim = 128u;
constexpr uint32_t kCursorPitch = 128u;
constexpr uint32_t kCursorPixels = 16384u;
constexpr uint32_t kCursorSlotBytes = 65536u;
constexpr uint32_t kCursorNumBuffers = 2u;
constexpr uint32_t kCursorTotalBytes = kCursorSlotBytes * kCursorNumBuffers;
constexpr uint32_t kCursorSlotAlign = 65536u;
constexpr uint32_t kOtgUpdateLockStatusBit = (1u << 8); // OTG_MASTER_UPDATE_LOCK.UPDATE_LOCK_STATUS[8]
constexpr uint32_t kOtgLockPollIters = 64u;
constexpr uint32_t kOtgLockPollDelayUs = 10u;
constexpr uint32_t kCursorMaxPipes = 4u;
constexpr uint32_t kCursorSramBytes = 16384u;
constexpr uint32_t kMallBlockBytes = 65536u;
constexpr uint32_t kMallUseForCursorBit = 0x4u;
constexpr uint32_t kCursorSettingsDefault = 0x300u;
constexpr uint32_t kFp16One = 0x3c00u;
constexpr uint32_t kCmControlBypassBit = 0x1u;
constexpr uint32_t kCmHdrMultMask = 0x7ffffu;
constexpr uint32_t kCmHdrMultOne = 0x1f000u;
constexpr uint8_t  kOdmVisKnown = 0x80u;
constexpr uint8_t  kOdmVisLeft  = 0x01u;
constexpr uint8_t  kOdmVisRight = 0x02u;
constexpr uint8_t  odm_vis_mask(bool leftEnabled, bool rightEnabled) {
    return static_cast<uint8_t>(kOdmVisKnown | (leftEnabled ? kOdmVisLeft : 0u) |
                                (rightEnabled ? kOdmVisRight : 0u));
}

constexpr uint32_t kSeg2HubpStride = 0xdcu;
constexpr uint32_t kSeg2DppStride = 0x16bu;
constexpr uint32_t kSeg2OtgStride = 0x80u;
constexpr uint32_t kSeg2HubpMallConfig = 0x05f7u;
constexpr uint32_t kSeg2HubpPrimaryAddr = 0x060au;
constexpr uint32_t kSeg2HubpPrimaryAddrHigh = 0x060bu;
constexpr uint32_t kSeg2HubpCursorSettings = 0x0653u;
constexpr uint32_t kSeg2HubpCursorControl = 0x0679u;
constexpr uint32_t kSeg2HubpCursorAddr = 0x067au;
constexpr uint32_t kSeg2HubpCursorAddrHigh = 0x067bu;
constexpr uint32_t kSeg2HubpCursorSize = 0x067cu;
constexpr uint32_t kSeg2HubpCursorPosition = 0x067du;
constexpr uint32_t kSeg2HubpCursorHotSpot = 0x067eu;
constexpr uint32_t kSeg2HubpCursorDstOffset = 0x0680u;
constexpr uint32_t kSeg2DppCursorCmControl = 0x0cf1u;
constexpr uint32_t kSeg2DppCursorCmScaleGY = 0x0cf4u;
constexpr uint32_t kSeg2DppCursorCmScaleRB = 0x0cf5u;
constexpr uint32_t kSeg2DppCursorCmMatrix = 0x0cf6u;
constexpr uint32_t kSeg2DppCmControl = 0x0d67u;
constexpr uint32_t kSeg2DppCmPostCscControl = 0x0d68u;
constexpr uint32_t kSeg2DppCmBiasCrR = 0x0d75u;
constexpr uint32_t kSeg2DppCmBiasYgCbB = 0x0d76u;
constexpr uint32_t kSeg2DppCmGamcorControl = 0x0d77u;
constexpr uint32_t kSeg2DppCmHdrMultCoef = 0x0dc1u;
constexpr uint32_t kSeg2DppCmDealpha = 0x0dc5u;
constexpr uint32_t kSeg2DppCmCoefFormat = 0x0dc6u;
constexpr uint32_t kSeg2OtgMasterUpdateLock = 0x1b89u;

// DMU Segment 3 (BASE_IDX 3, default 0x9000): MPCC_UPDATE_LOCK_SEL and MPC CUR_VUPDATE_LOCK_SET0..3.
// All offsets lie inside src/dcn41/dcn41_allow_ranges.h ([0x9000..0x91ef], [0x92b2..0x935c]).
constexpr uint32_t kDefaultDmuSeg3Base = 0x9000u;
constexpr uint32_t kSeg3Mpcc0UpdateLockSel = 0x0005u;    // MPCC0_MPCC_UPDATE_LOCK_SEL
constexpr uint32_t kSeg3MpccStride = 0x0015u;            // DCN 4.01 MPCC stride
constexpr uint32_t kSeg3CurVupdateLockSet0 = 0x02c5u;    // CUR_VUPDATE_LOCK_SET0 (0x02c5/ca/cf/d4)
constexpr uint32_t kSeg3CurVupdateLockSetStride = 0x0005u;
constexpr uint32_t kCurVupdateLockSetBit = 0x1u;

struct CursorSlotPlan { uint64_t slotOffset = 0, physAddr = 0, mcAddr = 0; uint32_t sizeBytes = 0; };
struct EncodedPos { uint32_t px = 0, py = 0, hx = 0, hy = 0, posReg = 0, hotReg = 0, dstOffset = 0; };
struct CursorPlaneConfig {
    uint32_t pipe = 0;
    uint64_t mcAddr = 0;
    uint32_t width = 0, height = 0;
    int32_t x = 0, y = 0;
    uint32_t hotX = 0, hotY = 0, pixClkKhz = 0;
    bool enabled = false;
    uint32_t hubp = UINT32_MAX;        // UINT32_MAX defaults to `pipe` (1:1 OTG->HUBP mapping)
    uint32_t partnerHubp = UINT32_MAX; // UINT32_MAX = 1:1 single-pipe; < kCursorMaxPipes = 2:1 ODM right HUBP
    uint32_t segmentWidth = 0u;        // 2:1 ODM per-pipe segment width (e.g. 1920 for 3840px 2:1 ODM)
    uint32_t rasterHeight = 0u;        // Optional physical raster height for 2:1 ODM vertical clipping (0 = unchecked)
};
constexpr uint32_t cursor_hubp_pipe(const CursorPlaneConfig &cfg) {
    return (cfg.hubp == UINT32_MAX) ? cfg.pipe : cfg.hubp;
}
constexpr bool cursor_is_odm_dual(const CursorPlaneConfig &cfg) {
    const uint32_t lead = cursor_hubp_pipe(cfg);
    return cfg.partnerHubp < kCursorMaxPipes && cfg.partnerHubp != lead && cfg.segmentWidth > 0u;
}
struct OdmCursorSegmentPlan {
    bool       leftEnabled = false;
    bool       rightEnabled = false;
    EncodedPos leftPos {};
    EncodedPos rightPos {};
};
struct CursorHw {
    void *cookie = nullptr;
    uint32_t (*rdSeg2)(void *, uint32_t) = nullptr;
    bool (*wrSeg2)(void *, uint32_t, uint32_t) = nullptr;
    void (*delayUs)(void *, uint32_t) = nullptr;
    uint32_t (*rdSeg3)(void *, uint32_t) = nullptr;
    bool (*wrSeg3)(void *, uint32_t, uint32_t) = nullptr;
};

constexpr uint8_t cursor_next_slot(uint8_t activeSlot, uint32_t totalBytes) {
    return (totalBytes >= kCursorTotalBytes) ? static_cast<uint8_t>((activeSlot ^ 1u) & 1u) : 0u;
}
constexpr uint64_t cursor_slot_byte_offset(uint8_t slot) {
    return static_cast<uint64_t>(slot & 1u) * kCursorSlotBytes;
}
constexpr uint64_t cursor_slot_mc_addr(uint64_t baseMcAddr, uint8_t slot, uint32_t totalBytes) {
    return baseMcAddr + ((totalBytes >= kCursorTotalBytes) ? cursor_slot_byte_offset(slot) : 0ull);
}

constexpr uint32_t cursor_pitch_for_width(uint32_t width) { return width >= 1u && width <= 64u ? 64u : 128u; }
constexpr uint32_t mall_cursor_bytes(bool enabled, uint32_t width, uint32_t height) {
    if (!enabled) return 0u;
    const uint32_t pitch = cursor_pitch_for_width(width);
    const uint32_t h = height == 0u || height > kCursorMaxDim ? kCursorMaxDim : height;
    const uint32_t bytes = pitch * 4u * h;
    return bytes <= kCursorSramBytes ? 0u : ((bytes + kMallBlockBytes - 1u) / kMallBlockBytes + 1u) * kMallBlockBytes;
}
constexpr uint32_t mall_cursor_bytes(bool enabled, uint32_t height) { return mall_cursor_bytes(enabled, 128u, height); }
constexpr bool mall_cursor_subvp_eligible(bool enabled, uint32_t width, uint32_t height) {
    return !enabled || (width >= 1u && width <= kCursorMaxDim && height >= 1u && height <= kCursorMaxDim &&
                        mall_cursor_bytes(true, width, height) == 0u);
}
constexpr uint32_t mall_cursor_select(uint32_t current, uint32_t reservedBytes, bool enabled,
                                     uint32_t width, uint32_t height, bool phantom) {
    const uint32_t bytes = mall_cursor_bytes(enabled, width, height);
    const bool use = !phantom && width >= 1u && width <= kCursorMaxDim && height >= 1u &&
                     height <= kCursorMaxDim && bytes && reservedBytes >= bytes;
    return use ? (current | kMallUseForCursorBit) : (current & ~kMallUseForCursorBit);
}

inline uint32_t hubp_reg(uint32_t pipe, uint32_t baseOff) { return baseOff + pipe * kSeg2HubpStride; }
inline uint32_t dpp_reg(uint32_t pipe, uint32_t baseOff) { return baseOff + pipe * kSeg2DppStride; }
inline uint32_t otg_reg(uint32_t pipe, uint32_t baseOff) { return baseOff + pipe * kSeg2OtgStride; }
inline uint32_t cursor_control_word(bool enabled, uint32_t width = kCursorMaxDim) {
    const bool is64 = cursor_pitch_for_width(width) == 64u;
    return (enabled ? 1u : 0u) | (1u << 2) | (2u << 8) |
           ((is64 ? 0u : 1u) << 16) | ((is64 ? 3u : 2u) << 24);
}
inline uint32_t cursor_cm_control_word(bool enabled) { return 0xa4u | (enabled ? 1u : 0u); }
inline uint32_t premultiply_argb(uint32_t argb) {
    const uint32_t alpha = argb >> 24;
    const uint32_t red = ((argb >> 16) & 0xffu) * alpha;
    const uint32_t green = ((argb >> 8) & 0xffu) * alpha;
    const uint32_t blue = (argb & 0xffu) * alpha;
    return (alpha << 24) | (((red + 127u) / 255u) << 16) | (((green + 127u) / 255u) << 8) | ((blue + 127u) / 255u);
}
inline void pack_cursor_with_pitch(const uint32_t *src, uint32_t srcW, uint32_t srcH,
                                   uint32_t pitch, uint32_t *dst) {
    if (!dst) return;
    for (uint32_t i = 0; i < kCursorPixels; ++i) dst[i] = 0u;
    const uint32_t width = srcW < kCursorMaxDim ? srcW : kCursorMaxDim;
    const uint32_t height = srcH < kCursorMaxDim ? srcH : kCursorMaxDim;
    if (!src || !srcW || !srcH || pitch < width || pitch > kCursorMaxDim) return;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
            dst[y * pitch + x] = premultiply_argb(src[y * srcW + x]);
}
inline void pack_cursor_surface(const uint32_t *src, uint32_t srcW, uint32_t srcH, uint32_t *dst) {
    pack_cursor_with_pitch(src, srcW, srcH, cursor_pitch_for_width(srcW), dst);
}
inline void pack_cursor_128x128(const uint32_t *src, uint32_t srcW, uint32_t srcH, uint32_t *dst) {
    pack_cursor_with_pitch(src, srcW, srcH, kCursorPitch, dst);
}

constexpr uint64_t cursor_clamp_u16(uint32_t v) {
    return v > 0xffffu ? 0xffffull : static_cast<uint64_t>(v);
}
constexpr uint64_t pack_cursor_mode_dims(uint32_t timingW, uint32_t timingH,
                                         uint32_t scaledW, uint32_t scaledH) {
    return cursor_clamp_u16(timingW) | (cursor_clamp_u16(timingH) << 16) |
           (cursor_clamp_u16(scaledW) << 32) | (cursor_clamp_u16(scaledH) << 48);
}
inline void unpack_cursor_mode_dims(uint64_t packed, uint32_t *timingW, uint32_t *timingH,
                                    uint32_t *scaledW, uint32_t *scaledH) {
    if (timingW) *timingW = static_cast<uint32_t>(packed & 0xffffu);
    if (timingH) *timingH = static_cast<uint32_t>((packed >> 16) & 0xffffu);
    if (scaledW) *scaledW = static_cast<uint32_t>((packed >> 32) & 0xffffu);
    if (scaledH) *scaledH = static_cast<uint32_t>((packed >> 48) & 0xffffu);
}

inline uint64_t cursor_scale_round_u64(uint32_t v, uint32_t num, uint32_t den) {
    if (den == 0u || num == den) return static_cast<uint64_t>(v);
    return (static_cast<uint64_t>(v) * static_cast<uint64_t>(num) + static_cast<uint64_t>(den >> 1)) /
           static_cast<uint64_t>(den);
}

inline int64_t cursor_scale_round_i64(int64_t v, uint32_t num, uint32_t den) {
    if (den == 0u || num == den) return v;
    const bool neg = v < 0;
    const uint64_t mag = neg ? (static_cast<uint64_t>(-(v + 1)) + 1ull) : static_cast<uint64_t>(v);
    const uint64_t q = mag / den;
    const uint64_t r = mag % den;
    const uint64_t remScaled = (r * static_cast<uint64_t>(num) + static_cast<uint64_t>(den >> 1)) / den;
    if (num != 0u && q > (static_cast<uint64_t>(INT64_MAX) - remScaled) / num) {
        return neg ? INT64_MIN : INT64_MAX;
    }
    const uint64_t res = q * static_cast<uint64_t>(num) + remScaled;
    if (res > static_cast<uint64_t>(INT64_MAX)) return neg ? INT64_MIN : INT64_MAX;
    return neg ? -static_cast<int64_t>(res) : static_cast<int64_t>(res);
}

inline void scale_cursor_dims(uint32_t rawW, uint32_t rawH, uint32_t rawHotX, uint32_t rawHotY,
                              uint32_t scaledW, uint32_t scaledH, uint32_t timingW, uint32_t timingH,
                              uint32_t *outW, uint32_t *outH, uint32_t *outHotX, uint32_t *outHotY) {
    uint32_t w = rawW < 1u ? 1u : (rawW > kCursorMaxDim ? kCursorMaxDim : rawW);
    uint32_t h = rawH < 1u ? 1u : (rawH > kCursorMaxDim ? kCursorMaxDim : rawH);
    uint32_t hx = rawHotX;
    uint32_t hy = rawHotY;
    if (scaledW != 0u && scaledH != 0u && timingW != 0u && timingH != 0u &&
        (scaledW != timingW || scaledH != timingH)) {
        const uint64_t sw = cursor_scale_round_u64(w, timingW, scaledW);
        const uint64_t sh = cursor_scale_round_u64(h, timingH, scaledH);
        const uint32_t dstW = sw < 1ull ? 1u : (sw > kCursorMaxDim ? kCursorMaxDim : static_cast<uint32_t>(sw));
        const uint32_t dstH = sh < 1ull ? 1u : (sh > kCursorMaxDim ? kCursorMaxDim : static_cast<uint32_t>(sh));
        // Map hotspot through actual resampled bitmap ratio so clamping dstW/dstH to kCursorMaxDim
        // keeps the hotspot aligned with the drawn tip pixel.
        const uint64_t shx = cursor_scale_round_u64(rawHotX, dstW, w);
        const uint64_t shy = cursor_scale_round_u64(rawHotY, dstH, h);
        w = dstW;
        h = dstH;
        hx = shx > static_cast<uint64_t>(w - 1u) ? (w - 1u) : static_cast<uint32_t>(shx);
        hy = shy > static_cast<uint64_t>(h - 1u) ? (h - 1u) : static_cast<uint32_t>(shy);
    } else {
        if (hx >= w) hx = w - 1u;
        if (hy >= h) hy = h - 1u;
    }
    if (outW) *outW = w;
    if (outH) *outH = h;
    if (outHotX) *outHotX = hx;
    if (outHotY) *outHotY = hy;
}

inline void scale_cursor_position(int32_t x, int32_t y,
                                  uint32_t rawHotX, uint32_t rawHotY,
                                  uint32_t outHotX, uint32_t outHotY,
                                  uint32_t scaledW, uint32_t scaledH,
                                  uint32_t timingW, uint32_t timingH,
                                  int32_t *outX, int32_t *outY) {
    int32_t px = x;
    int32_t py = y;
    if (scaledW != 0u && scaledH != 0u && timingW != 0u && timingH != 0u &&
        (scaledW != timingW || scaledH != timingH)) {
        const int64_t tipX = static_cast<int64_t>(x) + static_cast<int64_t>(rawHotX);
        const int64_t tipY = static_cast<int64_t>(y) + static_cast<int64_t>(rawHotY);
        int64_t physTipX = cursor_scale_round_i64(tipX, timingW, scaledW);
        int64_t physTipY = cursor_scale_round_i64(tipY, timingH, scaledH);
        // Keep in-bounds backing tips [0, scaled - 1] inside physical raster [0, timing - 1]
        // when scaled >= 2 * timing (where tip = scaled - 1 rounds to timing).
        if (tipX >= 0 && tipX < static_cast<int64_t>(scaledW) &&
            physTipX >= static_cast<int64_t>(timingW)) {
            physTipX = static_cast<int64_t>(timingW - 1u);
        }
        if (tipY >= 0 && tipY < static_cast<int64_t>(scaledH) &&
            physTipY >= static_cast<int64_t>(timingH)) {
            physTipY = static_cast<int64_t>(timingH - 1u);
        }
        const int64_t physX = physTipX - static_cast<int64_t>(outHotX);
        const int64_t physY = physTipY - static_cast<int64_t>(outHotY);
        px = physX < INT32_MIN ? INT32_MIN : (physX > INT32_MAX ? INT32_MAX : static_cast<int32_t>(physX));
        py = physY < INT32_MIN ? INT32_MIN : (physY > INT32_MAX ? INT32_MAX : static_cast<int32_t>(physY));
    }
    if (outX) *outX = px;
    if (outY) *outY = py;
}

inline void scale_and_pack_cursor_surface(const uint32_t *src, uint32_t srcW, uint32_t srcH,
                                          uint32_t dstW, uint32_t dstH, uint32_t *dst) {
    if (!dst) return;
    if (srcW == dstW && srcH == dstH) {
        pack_cursor_surface(src, srcW, srcH, dst);
        return;
    }
    for (uint32_t i = 0u; i < kCursorPixels; ++i) dst[i] = 0u;
    if (!src || !srcW || !srcH || !dstW || !dstH ||
        srcW > kCursorMaxDim || srcH > kCursorMaxDim ||
        dstW > kCursorMaxDim || dstH > kCursorMaxDim) {
        return;
    }
    const uint32_t pitch = cursor_pitch_for_width(dstW);
    const int64_t denX = static_cast<int64_t>(2u * dstW);
    const int64_t denY = static_cast<int64_t>(2u * dstH);
    const int64_t maxFpX = static_cast<int64_t>(srcW - 1u) * 256ll;
    const int64_t maxFpY = static_cast<int64_t>(srcH - 1u) * 256ll;
    for (uint32_t dy = 0u; dy < dstH; ++dy) {
        const int64_t numY = static_cast<int64_t>(2u * dy + 1u) * static_cast<int64_t>(srcH) -
                             static_cast<int64_t>(dstH);
        uint32_t sy0 = 0u, sy1 = 0u, fy = 0u;
        if (numY > 0 && srcH > 1u) {
            const int64_t fpY = (numY * 256ll + (denY >> 1)) / denY;
            if (fpY >= maxFpY) {
                sy0 = srcH - 1u;
                sy1 = srcH - 1u;
            } else {
                sy0 = static_cast<uint32_t>(fpY >> 8);
                sy1 = sy0 + 1u;
                fy = static_cast<uint32_t>(fpY & 0xff);
            }
        }
        const uint32_t wy0 = 256u - fy;
        const uint32_t wy1 = fy;
        for (uint32_t dx = 0u; dx < dstW; ++dx) {
            const int64_t numX = static_cast<int64_t>(2u * dx + 1u) * static_cast<int64_t>(srcW) -
                                 static_cast<int64_t>(dstW);
            uint32_t sx0 = 0u, sx1 = 0u, fx = 0u;
            if (numX > 0 && srcW > 1u) {
                const int64_t fpX = (numX * 256ll + (denX >> 1)) / denX;
                if (fpX >= maxFpX) {
                    sx0 = srcW - 1u;
                    sx1 = srcW - 1u;
                } else {
                    sx0 = static_cast<uint32_t>(fpX >> 8);
                    sx1 = sx0 + 1u;
                    fx = static_cast<uint32_t>(fpX & 0xff);
                }
            }
            const uint32_t wx0 = 256u - fx;
            const uint32_t wx1 = fx;
            // Premultiply before bilinear blend so translucent edges never pick up dark RGB halos.
            const uint32_t p00 = premultiply_argb(src[sy0 * srcW + sx0]);
            const uint32_t p10 = premultiply_argb(src[sy0 * srcW + sx1]);
            const uint32_t p01 = premultiply_argb(src[sy1 * srcW + sx0]);
            const uint32_t p11 = premultiply_argb(src[sy1 * srcW + sx1]);
            const uint32_t w00 = wx0 * wy0;
            const uint32_t w10 = wx1 * wy0;
            const uint32_t w01 = wx0 * wy1;
            const uint32_t w11 = wx1 * wy1;
            const uint32_t a = (((p00 >> 24) & 0xffu) * w00 + ((p10 >> 24) & 0xffu) * w10 +
                                ((p01 >> 24) & 0xffu) * w01 + ((p11 >> 24) & 0xffu) * w11 + 32768u) >> 16;
            const uint32_t r = (((p00 >> 16) & 0xffu) * w00 + ((p10 >> 16) & 0xffu) * w10 +
                                ((p01 >> 16) & 0xffu) * w01 + ((p11 >> 16) & 0xffu) * w11 + 32768u) >> 16;
            const uint32_t g = (((p00 >> 8) & 0xffu) * w00 + ((p10 >> 8) & 0xffu) * w10 +
                                ((p01 >> 8) & 0xffu) * w01 + ((p11 >> 8) & 0xffu) * w11 + 32768u) >> 16;
            const uint32_t b = ((p00 & 0xffu) * w00 + (p10 & 0xffu) * w10 +
                                (p01 & 0xffu) * w01 + (p11 & 0xffu) * w11 + 32768u) >> 16;
            dst[dy * pitch + dx] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
}

inline bool plan_cursor_slot(uint64_t bar0Phys, uint64_t bar0Size, uint64_t consolePhys,
                             uint64_t consoleLen, uint64_t hubpPrimaryMc, CursorSlotPlan *out) {
    if (!out) return false;
    *out = CursorSlotPlan {};
    const uint64_t max = UINT64_MAX;
    if (!bar0Phys || !consolePhys || bar0Size < kCursorSlotBytes || bar0Size > max - bar0Phys ||
        consolePhys < bar0Phys || consoleLen < 4096u) return false;
    const uint64_t barEnd = bar0Phys + bar0Size;
    if (consolePhys >= barEnd || consoleLen > barEnd - consolePhys) return false;
    const uint64_t consoleOff = consolePhys - bar0Phys;
    if (hubpPrimaryMc < consoleOff || consoleLen > max - consoleOff) return false;
    const uint64_t end = consoleOff + consoleLen;
    if (end > max - (kCursorSlotAlign - 1u)) return false;
    const uint64_t slotOffset = (end + kCursorSlotAlign - 1u) & ~(uint64_t)(kCursorSlotAlign - 1u);
    if (slotOffset > bar0Size || kCursorSlotBytes > bar0Size - slotOffset ||
        slotOffset > max - bar0Phys || slotOffset > max - (hubpPrimaryMc - consoleOff)) return false;
    const uint64_t phys = bar0Phys + slotOffset;
    const uint64_t mc = hubpPrimaryMc - consoleOff + slotOffset;
    if (phys > max - kCursorSlotBytes || mc > max - kCursorSlotBytes) return false;
    const bool fitDouble = (kCursorTotalBytes <= bar0Size - slotOffset) &&
                           (phys <= max - kCursorTotalBytes) &&
                           (mc <= max - kCursorTotalBytes);
    out->slotOffset = slotOffset;
    out->physAddr = phys;
    out->mcAddr = mc;
    out->sizeBytes = fitDouble ? kCursorTotalBytes : kCursorSlotBytes;
    return true;
}

inline void encode_cursor_position(int32_t x, int32_t y, uint32_t curW, uint32_t curH,
                                   uint32_t hotX, uint32_t hotY, uint32_t pixClkKhz, EncodedPos *out) {
    if (!out) return;
    const int64_t left = (int64_t)x - hotX;
    const int64_t top = (int64_t)y - hotY;
    const uint32_t w = curW < 1u ? 1u : (curW > kCursorMaxDim ? kCursorMaxDim : curW);
    const uint32_t h = curH < 1u ? 1u : (curH > kCursorMaxDim ? kCursorMaxDim : curH);
    out->px = left < 0 ? 0u : (left > 0x7fff ? 0x7fffu : (uint32_t)left);
    out->py = top < 0 ? 0u : (top > 0x7fff ? 0x7fffu : (uint32_t)top);
    out->hx = left < 0 ? (uint32_t)((-left < (int64_t)w - 1) ? -left : (int64_t)w - 1) : 0u;
    out->hy = top < 0 ? (uint32_t)((-top < (int64_t)h - 1) ? -top : (int64_t)h - 1) : 0u;
    out->posReg = (out->py & 0x7fffu) | ((out->px & 0x7fffu) << 15);
    out->hotReg = (out->hy & 0xffffu) | ((out->hx & 0xffffu) << 16);
    out->dstOffset = pixClkKhz ? (uint32_t)(((uint64_t)out->px * 50000u) / pixClkKhz) : 0u;
}

inline void plan_odm_cursor_segments(int32_t x, int32_t y, uint32_t curW, uint32_t curH,
                                     uint32_t hotX, uint32_t hotY, uint32_t segW,
                                     uint32_t rasterH, uint32_t pixClkKhz, bool enabled,
                                     OdmCursorSegmentPlan *out) {
    if (!out) return;
    *out = OdmCursorSegmentPlan {};
    const uint32_t w = curW < 1u ? 1u : (curW > kCursorMaxDim ? kCursorMaxDim : curW);
    const uint32_t h = curH < 1u ? 1u : (curH > kCursorMaxDim ? kCursorMaxDim : curH);
    const int64_t left = static_cast<int64_t>(x) - static_cast<int64_t>(hotX);
    const int64_t top = static_cast<int64_t>(y) - static_cast<int64_t>(hotY);
    const uint32_t segPixClkKhz = (pixClkKhz >= 2u) ? (pixClkKhz / 2u) : pixClkKhz;
    const bool vertVis = enabled && segW > 0u &&
                         (top + static_cast<int64_t>(h) > 0) &&
                         (rasterH == 0u || top < static_cast<int64_t>(rasterH));
    if (!vertVis) return;

    const int32_t clampY = top < INT32_MIN ? INT32_MIN : (top > INT32_MAX ? INT32_MAX : static_cast<int32_t>(top));

    // Left segment covers [0, segW).
    if (left + static_cast<int64_t>(w) > 0 && left < static_cast<int64_t>(segW)) {
        const int32_t lx = left < INT32_MIN ? INT32_MIN : (left > INT32_MAX ? INT32_MAX : static_cast<int32_t>(left));
        out->leftEnabled = true;
        encode_cursor_position(lx, clampY, w, h, 0u, 0u, segPixClkKhz, &out->leftPos);
    }

    // Right segment covers [segW, 2 * segW).
    const int64_t rightLeft = left - static_cast<int64_t>(segW);
    if (rightLeft + static_cast<int64_t>(w) > 0 && rightLeft < static_cast<int64_t>(segW)) {
        const int32_t rx = rightLeft < INT32_MIN ? INT32_MIN : (rightLeft > INT32_MAX ? INT32_MAX : static_cast<int32_t>(rightLeft));
        out->rightEnabled = true;
        encode_cursor_position(rx, clampY, w, h, 0u, 0u, segPixClkKhz, &out->rightPos);
    }
}

inline bool clear_cursor_mall(const CursorHw &hw, uint32_t pipe) {
    const uint32_t reg = hubp_reg(pipe, kSeg2HubpMallConfig);
    const uint32_t value = hw.rdSeg2(hw.cookie, reg);
    if (value == UINT32_MAX) return false;
    return !(value & kMallUseForCursorBit) || hw.wrSeg2(hw.cookie, reg, value & ~kMallUseForCursorBit);
}
// On DCN 4.01, cursor composition (CM_CUR0) lives inside the DPP Color Management
// block; leaving CM_CONTROL.CM_BYPASS = 1 (UEFI GOP / reset default) bypasses CM_CUR0
// and makes the cursor invisible. When CM_BYPASS is set, initialize CM sub-blocks to
// identity before clearing CM_BYPASS last (under the caller's OTG update lock). When
// CM_BYPASS is already 0, leave CM registers untouched to preserve CM_POST_CSC state.
inline bool ensure_cursor_cm_enabled(const CursorHw &hw, uint32_t pipe) {
    const uint32_t cmCtlReg = dpp_reg(pipe, kSeg2DppCmControl);
    const uint32_t cmCtl = hw.rdSeg2(hw.cookie, cmCtlReg);
    if (cmCtl == UINT32_MAX) return false;
    if (!(cmCtl & kCmControlBypassBit)) return true;
    const uint32_t hdrReg = dpp_reg(pipe, kSeg2DppCmHdrMultCoef);
    const uint32_t hdrVal = hw.rdSeg2(hw.cookie, hdrReg);
    if (hdrVal == UINT32_MAX) return false;
    const uint32_t regs[] = {
        dpp_reg(pipe, kSeg2DppCmPostCscControl),
        dpp_reg(pipe, kSeg2DppCmBiasCrR),
        dpp_reg(pipe, kSeg2DppCmBiasYgCbB),
        dpp_reg(pipe, kSeg2DppCmDealpha),
        dpp_reg(pipe, kSeg2DppCmCoefFormat),
        dpp_reg(pipe, kSeg2DppCmGamcorControl),
        hdrReg,
        cmCtlReg,
    };
    const uint32_t vals[] = {
        0u,
        0u,
        0u,
        0u,
        0u,
        0u,
        (hdrVal & ~kCmHdrMultMask) | kCmHdrMultOne,
        cmCtl & ~kCmControlBypassBit,
    };
    for (uint32_t i = 0u; i < sizeof(regs) / sizeof(regs[0]); ++i) {
        if (!hw.wrSeg2(hw.cookie, regs[i], vals[i])) return false;
    }
    return true;
}
inline bool cursor_write_visibility(const CursorHw &hw, uint32_t pipe, bool enabled, uint32_t width = kCursorMaxDim) {
    const bool hubpOk = hw.wrSeg2(hw.cookie, hubp_reg(pipe, kSeg2HubpCursorControl), cursor_control_word(enabled, width));
    const bool dppOk = hw.wrSeg2(hw.cookie, dpp_reg(pipe, kSeg2DppCursorCmControl), cursor_cm_control_word(enabled));
    return hubpOk && dppOk;
}
inline bool cursor_set_visibility(const CursorHw &hw, uint32_t pipe, bool enabled, uint32_t width = kCursorMaxDim) {
    const bool mallOk = clear_cursor_mall(hw, pipe);
    if (enabled && !mallOk) return false;
    return cursor_write_visibility(hw, pipe, enabled, width) && mallOk;
}

inline bool lock_otg_master_update(const CursorHw &hw, uint32_t lockReg) {
    if (!hw.wrSeg2(hw.cookie, lockReg, 1u)) return false;
    if (hw.rdSeg2) {
        for (uint32_t i = 0u; i < kOtgLockPollIters; ++i) {
            const uint32_t st = hw.rdSeg2(hw.cookie, lockReg);
            if (st == UINT32_MAX) {
                (void)hw.wrSeg2(hw.cookie, lockReg, 0u);
                return false;
            }
            if ((st & kOtgUpdateLockStatusBit) != 0u) break;
            if (hw.delayUs) hw.delayUs(hw.cookie, kOtgLockPollDelayUs);
        }
    }
    return true;
}

constexpr uint32_t mpcc_update_lock_sel_reg(uint32_t pipe) {
    return kSeg3Mpcc0UpdateLockSel + pipe * kSeg3MpccStride;
}

constexpr uint32_t cur_vupdate_lock_reg(uint32_t lockSet) {
    return kSeg3CurVupdateLockSet0 + lockSet * kSeg3CurVupdateLockSetStride;
}

inline uint32_t resolve_cursor_lock_set(const CursorHw &hw, uint32_t pipe, uint32_t fallbackOtg) {
    if (hw.rdSeg3 && pipe < kCursorMaxPipes) {
        const uint32_t v = hw.rdSeg3(hw.cookie, mpcc_update_lock_sel_reg(pipe));
        if (v != UINT32_MAX && (v & 0xFu) < kCursorMaxPipes) {
            return v & 0xFu;
        }
    }
    return fallbackOtg;
}

inline bool cursor_pipe_needs_cm_enable(const CursorHw &hw, uint32_t pipe) {
    if (!hw.rdSeg2 || pipe >= kCursorMaxPipes) return false;
    const uint32_t cmCtl = hw.rdSeg2(hw.cookie, dpp_reg(pipe, kSeg2DppCmControl));
    return cmCtl != UINT32_MAX && (cmCtl & kCmControlBypassBit) != 0u;
}

// Returns true when program_cursor_plane() needs OTG_MASTER_UPDATE_LOCK (either no seg3 MPC
// callback was wired or CM_CONTROL.CM_BYPASS == 1 must be cleared alongside CM sub-blocks).
inline bool cursor_program_needs_otg_lock(const CursorHw &hw, const CursorPlaneConfig &cfg) {
    if (!hw.wrSeg3) return true;
    if (!cfg.enabled) return false;
    const uint32_t hubp = cursor_hubp_pipe(cfg);
    if (cursor_pipe_needs_cm_enable(hw, hubp)) return true;
    if (cursor_is_odm_dual(cfg) && cursor_pipe_needs_cm_enable(hw, cfg.partnerHubp)) return true;
    return false;
}

struct CursorUpdateLock {
    bool     useMpc  { false };
    uint32_t otgReg  { 0u };
    uint32_t lock0   { 0u };
    uint32_t lock1   { UINT32_MAX };
};

// DCN 4.01 MPC CUR_VUPDATE_LOCK_SET[lockSet] atomically brackets cursor-only updates without
// contending on OTG_MASTER_UPDATE_LOCK or spinning on UPDATE_LOCK_STATUS / IODelay.
inline bool acquire_cursor_lock(const CursorHw &hw, uint32_t otg, uint32_t hubp,
                                uint32_t partnerHubp, bool useMpc, CursorUpdateLock *out) {
    if (!out) return false;
    *out = CursorUpdateLock {};
    if (useMpc && hw.wrSeg3) {
        out->useMpc = true;
        out->lock0 = resolve_cursor_lock_set(hw, hubp, otg);
        if (partnerHubp < kCursorMaxPipes && partnerHubp != hubp) {
            const uint32_t l1 = resolve_cursor_lock_set(hw, partnerHubp, otg);
            if (l1 != out->lock0) out->lock1 = l1;
        }
        if (!hw.wrSeg3(hw.cookie, cur_vupdate_lock_reg(out->lock0), kCurVupdateLockSetBit)) {
            return false;
        }
        if (out->lock1 < kCursorMaxPipes &&
            !hw.wrSeg3(hw.cookie, cur_vupdate_lock_reg(out->lock1), kCurVupdateLockSetBit)) {
            (void)hw.wrSeg3(hw.cookie, cur_vupdate_lock_reg(out->lock0), 0u);
            return false;
        }
        return true;
    }
    out->useMpc = false;
    out->otgReg = otg_reg(otg, kSeg2OtgMasterUpdateLock);
    return lock_otg_master_update(hw, out->otgReg);
}

inline bool release_cursor_lock(const CursorHw &hw, const CursorUpdateLock &lk) {
    if (lk.useMpc) {
        bool ok = true;
        if (lk.lock1 < kCursorMaxPipes) {
            ok = hw.wrSeg3(hw.cookie, cur_vupdate_lock_reg(lk.lock1), 0u) && ok;
        }
        ok = hw.wrSeg3(hw.cookie, cur_vupdate_lock_reg(lk.lock0), 0u) && ok;
        return ok;
    }
    return hw.wrSeg2(hw.cookie, lk.otgReg, 0u);
}

inline bool program_cursor_pipe_locked(const CursorHw &hw, uint32_t hubp, uint64_t mcAddr,
                                       uint32_t width, uint32_t height, const EncodedPos &pos,
                                       bool enabled) {
    bool ok = clear_cursor_mall(hw, hubp);
    const uint32_t addr = hubp_reg(hubp, kSeg2HubpCursorAddr);
    const uint32_t settings = hubp_reg(hubp, kSeg2HubpCursorSettings);
    const uint32_t size = hubp_reg(hubp, kSeg2HubpCursorSize);
    const uint32_t regs[] = { settings, addr, addr + 1u, size,
        hubp_reg(hubp, kSeg2HubpCursorPosition), hubp_reg(hubp, kSeg2HubpCursorHotSpot),
        hubp_reg(hubp, kSeg2HubpCursorDstOffset) };
    // DCN 4.01 CURSOR_SIZE uses 1-based 9-bit width/height (dcn32_hubp.c hubp32_cursor_set_attributes).
    const uint32_t vals[] = { kCursorSettingsDefault, (uint32_t)mcAddr, (uint32_t)(mcAddr >> 32) & 0xffffu,
        (height & 0x1ffu) | ((width & 0x1ffu) << 16), pos.posReg, pos.hotReg, pos.dstOffset };
    for (uint32_t i = 0; ok && i < sizeof(regs) / sizeof(regs[0]); ++i)
        ok = hw.wrSeg2(hw.cookie, regs[i], vals[i]);
    if (enabled && ok)
        ok = ensure_cursor_cm_enabled(hw, hubp);
    if (enabled && ok)
        ok = hw.wrSeg2(hw.cookie, hubp_reg(hubp, kSeg2HubpCursorControl), cursor_control_word(true, width));
    if (ok)
        ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmScaleGY), kFp16One);
    if (ok)
        ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmScaleRB), kFp16One);
    if (ok)
        ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmMatrix), 0u);
    if (enabled && ok)
        ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmControl), cursor_cm_control_word(true));
    if (!enabled) ok = cursor_write_visibility(hw, hubp, false, width) && ok;
    return ok;
}

inline bool program_cursor_plane(const CursorHw &hw, const CursorPlaneConfig &cfg,
                                 uint8_t *outOdmVisMask = nullptr) {
    if (outOdmVisMask) *outOdmVisMask = 0u;
    const uint32_t hubp = cursor_hubp_pipe(cfg);
    if (cfg.pipe >= kCursorMaxPipes || hubp >= kCursorMaxPipes || cfg.width < 1u || cfg.width > kCursorMaxDim ||
        cfg.height < 1u || cfg.height > kCursorMaxDim || !cfg.mcAddr || !hw.rdSeg2 || !hw.wrSeg2) return false;
    const bool odmDual = cursor_is_odm_dual(cfg);
    const bool useMpcLock = !cursor_program_needs_otg_lock(hw, cfg);
    CursorUpdateLock lk {};
    if (!acquire_cursor_lock(hw, cfg.pipe, hubp, odmDual ? cfg.partnerHubp : UINT32_MAX, useMpcLock, &lk)) {
        return false;
    }
    bool ok = true;
    uint8_t newMask = 0u;
    if (odmDual) {
        OdmCursorSegmentPlan plan {};
        plan_odm_cursor_segments(cfg.x, cfg.y, cfg.width, cfg.height, cfg.hotX, cfg.hotY,
                                 cfg.segmentWidth, cfg.rasterHeight, cfg.pixClkKhz, cfg.enabled, &plan);
        ok = program_cursor_pipe_locked(hw, hubp, cfg.mcAddr, cfg.width, cfg.height,
                                        plan.leftPos, plan.leftEnabled);
        if (ok && cfg.enabled && !plan.leftEnabled && cursor_pipe_needs_cm_enable(hw, hubp)) {
            ok = ensure_cursor_cm_enabled(hw, hubp);
        }
        if (ok) {
            ok = program_cursor_pipe_locked(hw, cfg.partnerHubp, cfg.mcAddr, cfg.width, cfg.height,
                                            plan.rightPos, plan.rightEnabled);
        }
        if (ok && cfg.enabled && !plan.rightEnabled && cursor_pipe_needs_cm_enable(hw, cfg.partnerHubp)) {
            ok = ensure_cursor_cm_enabled(hw, cfg.partnerHubp);
        }
        if (ok) {
            newMask = odm_vis_mask(plan.leftEnabled, plan.rightEnabled);
        }
    } else {
        EncodedPos pos {};
        encode_cursor_position(cfg.x, cfg.y, cfg.width, cfg.height, cfg.hotX, cfg.hotY, cfg.pixClkKhz, &pos);
        ok = program_cursor_pipe_locked(hw, hubp, cfg.mcAddr, cfg.width, cfg.height, pos, cfg.enabled);
    }
    const bool unlockOk = release_cursor_lock(hw, lk);
    if (ok && unlockOk && outOdmVisMask) {
        *outOdmVisMask = newMask;
    }
    return ok && unlockOk;
}

inline bool move_cursor_plane(const CursorHw &hw, const CursorPlaneConfig &cfg, bool visibilityChanged,
                              uint8_t *ioOdmVisMask = nullptr) {
    const uint32_t hubp = cursor_hubp_pipe(cfg);
    const bool odmDual = cursor_is_odm_dual(cfg);
    if (cfg.pipe >= kCursorMaxPipes || hubp >= kCursorMaxPipes || cfg.width < 1u || cfg.width > kCursorMaxDim ||
        cfg.height < 1u || cfg.height > kCursorMaxDim || !hw.wrSeg2 ||
        ((visibilityChanged || odmDual) && !hw.rdSeg2)) {
        if (ioOdmVisMask) *ioOdmVisMask = 0u;
        return false;
    }
    // Prefer MPC CUR_VUPDATE_LOCK_SET (zero polling, zero OTG_MASTER_UPDATE_LOCK contention with
    // 160 Hz flips) whenever seg3 callbacks are wired; fall back to OTG_MASTER_UPDATE_LOCK otherwise.
    CursorUpdateLock lk {};
    if (!acquire_cursor_lock(hw, cfg.pipe, hubp, odmDual ? cfg.partnerHubp : UINT32_MAX,
                             /*useMpc=*/(hw.wrSeg3 != nullptr), &lk)) {
        if (ioOdmVisMask) *ioOdmVisMask = 0u;
        return false;
    }
    bool ok = true;
    uint8_t newMask = 0u;
    if (odmDual) {
        OdmCursorSegmentPlan plan {};
        plan_odm_cursor_segments(cfg.x, cfg.y, cfg.width, cfg.height, cfg.hotX, cfg.hotY,
                                 cfg.segmentWidth, cfg.rasterHeight, cfg.pixClkKhz, cfg.enabled, &plan);
        newMask = odm_vis_mask(plan.leftEnabled, plan.rightEnabled);
        const bool havePrev = (!visibilityChanged && ioOdmVisMask != nullptr &&
                               ((*ioOdmVisMask & kOdmVisKnown) != 0u));
        const uint8_t prevMask = havePrev ? *ioOdmVisMask : 0u;
        const uint32_t pipes[2] = { hubp, cfg.partnerHubp };
        const bool enabled[2] = { plan.leftEnabled, plan.rightEnabled };
        const uint8_t bits[2] = { kOdmVisLeft, kOdmVisRight };
        const EncodedPos *positions[2] = { &plan.leftPos, &plan.rightPos };
        for (uint32_t i = 0u; ok && i < 2u; ++i) {
            const uint32_t p = pipes[i];
            const bool pipeVisChanged = !havePrev || (enabled[i] != ((prevMask & bits[i]) != 0u));
            if (enabled[i]) {
                const uint32_t regs[3] = {
                    hubp_reg(p, kSeg2HubpCursorPosition),
                    hubp_reg(p, kSeg2HubpCursorHotSpot),
                    hubp_reg(p, kSeg2HubpCursorDstOffset),
                };
                const uint32_t vals[3] = {
                    positions[i]->posReg, positions[i]->hotReg, positions[i]->dstOffset
                };
                for (uint32_t r = 0u; ok && r < 3u; ++r) ok = hw.wrSeg2(hw.cookie, regs[r], vals[r]);
                if (pipeVisChanged) {
                    if (ok) ok = clear_cursor_mall(hw, p);
                    if (ok) ok = ensure_cursor_cm_enabled(hw, p);
                    if (visibilityChanged) {
                        if (ok) ok = hw.wrSeg2(hw.cookie, dpp_reg(p, kSeg2DppCursorCmScaleGY), kFp16One);
                        if (ok) ok = hw.wrSeg2(hw.cookie, dpp_reg(p, kSeg2DppCursorCmScaleRB), kFp16One);
                        if (ok) ok = hw.wrSeg2(hw.cookie, dpp_reg(p, kSeg2DppCursorCmMatrix), 0u);
                    }
                    if (ok) ok = cursor_write_visibility(hw, p, true, cfg.width);
                }
            } else if (pipeVisChanged) {
                ok = cursor_write_visibility(hw, p, false, cfg.width);
            }
        }
    } else {
        if (visibilityChanged) ok = clear_cursor_mall(hw, hubp);
        EncodedPos pos {};
        encode_cursor_position(cfg.x, cfg.y, cfg.width, cfg.height, cfg.hotX, cfg.hotY, cfg.pixClkKhz, &pos);
        const uint32_t regs[] = { hubp_reg(hubp, kSeg2HubpCursorPosition),
            hubp_reg(hubp, kSeg2HubpCursorHotSpot), hubp_reg(hubp, kSeg2HubpCursorDstOffset) };
        const uint32_t vals[] = { pos.posReg, pos.hotReg, pos.dstOffset };
        for (uint32_t i = 0; ok && i < 3u; ++i) ok = hw.wrSeg2(hw.cookie, regs[i], vals[i]);
        if (visibilityChanged) {
            if (cfg.enabled && ok) {
                ok = ensure_cursor_cm_enabled(hw, hubp);
                if (ok) ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmScaleGY), kFp16One);
                if (ok) ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmScaleRB), kFp16One);
                if (ok) ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmMatrix), 0u);
                if (ok) ok = cursor_write_visibility(hw, hubp, true, cfg.width);
            }
            if (!cfg.enabled) ok = cursor_write_visibility(hw, hubp, false, cfg.width) && ok;
        }
    }
    const bool unlockOk = release_cursor_lock(hw, lk);
    if (ioOdmVisMask) {
        *ioOdmVisMask = (ok && unlockOk && odmDual) ? newMask : 0u;
    }
    return ok && unlockOk;
}

inline bool disable_cursor_plane_pipes(const CursorHw &hw, uint32_t otgPipe,
                                       uint32_t hubp, uint32_t partnerHubp = UINT32_MAX) {
    if (otgPipe >= kCursorMaxPipes || hubp >= kCursorMaxPipes || !hw.rdSeg2 || !hw.wrSeg2) return false;
    CursorUpdateLock lk {};
    if (!acquire_cursor_lock(hw, otgPipe, hubp, partnerHubp,
                             /*useMpc=*/(hw.wrSeg3 != nullptr), &lk)) {
        return false;
    }
    bool ok = cursor_set_visibility(hw, hubp, false);
    if (partnerHubp < kCursorMaxPipes && partnerHubp != hubp) {
        ok = cursor_set_visibility(hw, partnerHubp, false) && ok;
    }
    const bool unlockOk = release_cursor_lock(hw, lk);
    return ok && unlockOk;
}

inline bool disable_cursor_plane(const CursorHw &hw, uint32_t pipe) {
    return disable_cursor_plane_pipes(hw, pipe, pipe, UINT32_MAX);
}

}

#endif
