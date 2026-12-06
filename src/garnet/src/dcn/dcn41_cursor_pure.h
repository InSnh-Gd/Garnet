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
constexpr uint32_t kSeg2OtgMasterUpdateLock = 0x1b89u;

struct CursorSlotPlan { uint64_t slotOffset = 0, physAddr = 0, mcAddr = 0; uint32_t sizeBytes = 0; };
struct EncodedPos { uint32_t px = 0, py = 0, hx = 0, hy = 0, posReg = 0, hotReg = 0, dstOffset = 0; };
struct CursorPlaneConfig {
    uint32_t pipe = 0;
    uint64_t mcAddr = 0;
    uint32_t width = 0, height = 0;
    int32_t x = 0, y = 0;
    uint32_t hotX = 0, hotY = 0, pixClkKhz = 0;
    bool enabled = false;
    uint32_t hubp = UINT32_MAX; // UINT32_MAX defaults to `pipe` (1:1 OTG->HUBP mapping)
};
constexpr uint32_t cursor_hubp_pipe(const CursorPlaneConfig &cfg) {
    return (cfg.hubp == UINT32_MAX) ? cfg.pipe : cfg.hubp;
}
struct CursorHw {
    void *cookie = nullptr;
    uint32_t (*rdSeg2)(void *, uint32_t) = nullptr;
    bool (*wrSeg2)(void *, uint32_t, uint32_t) = nullptr;
    void (*delayUs)(void *, uint32_t) = nullptr;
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

inline bool program_cursor_plane(const CursorHw &hw, const CursorPlaneConfig &cfg) {
    const uint32_t hubp = cursor_hubp_pipe(cfg);
    if (cfg.pipe >= kCursorMaxPipes || hubp >= kCursorMaxPipes || cfg.width < 1u || cfg.width > kCursorMaxDim ||
        cfg.height < 1u || cfg.height > kCursorMaxDim || !cfg.mcAddr || !hw.rdSeg2 || !hw.wrSeg2) return false;
    const uint32_t lock = otg_reg(cfg.pipe, kSeg2OtgMasterUpdateLock);
    if (!lock_otg_master_update(hw, lock)) return false;
    bool ok = clear_cursor_mall(hw, hubp);
    const uint32_t addr = hubp_reg(hubp, kSeg2HubpCursorAddr);
    const uint32_t settings = hubp_reg(hubp, kSeg2HubpCursorSettings);
    const uint32_t size = hubp_reg(hubp, kSeg2HubpCursorSize);
    EncodedPos pos {};
    encode_cursor_position(cfg.x, cfg.y, cfg.width, cfg.height, cfg.hotX, cfg.hotY, cfg.pixClkKhz, &pos);
    const uint32_t regs[] = { settings, addr, addr + 1u, size,
        hubp_reg(hubp, kSeg2HubpCursorPosition), hubp_reg(hubp, kSeg2HubpCursorHotSpot),
        hubp_reg(hubp, kSeg2HubpCursorDstOffset) };
    // DCN 4.01 CURSOR_SIZE uses 1-based 9-bit width/height (dcn32_hubp.c hubp32_cursor_set_attributes).
    const uint32_t vals[] = { kCursorSettingsDefault, (uint32_t)cfg.mcAddr, (uint32_t)(cfg.mcAddr >> 32) & 0xffffu,
        (cfg.height & 0x1ffu) | ((cfg.width & 0x1ffu) << 16), pos.posReg, pos.hotReg, pos.dstOffset };
    for (uint32_t i = 0; ok && i < sizeof(regs) / sizeof(regs[0]); ++i)
        ok = hw.wrSeg2(hw.cookie, regs[i], vals[i]);
    if (cfg.enabled && ok)
        ok = ensure_cursor_cm_enabled(hw, hubp);
    if (cfg.enabled && ok)
        ok = hw.wrSeg2(hw.cookie, hubp_reg(hubp, kSeg2HubpCursorControl), cursor_control_word(true, cfg.width));
    if (ok)
        ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmScaleGY), kFp16One);
    if (ok)
        ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmScaleRB), kFp16One);
    if (ok)
        ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmMatrix), 0u);
    if (cfg.enabled && ok)
        ok = hw.wrSeg2(hw.cookie, dpp_reg(hubp, kSeg2DppCursorCmControl), cursor_cm_control_word(true));
    if (!cfg.enabled) ok = cursor_write_visibility(hw, hubp, false, cfg.width) && ok;
    const bool unlockOk = hw.wrSeg2(hw.cookie, lock, 0u);
    return ok && unlockOk;
}

inline bool move_cursor_plane(const CursorHw &hw, const CursorPlaneConfig &cfg, bool visibilityChanged) {
    const uint32_t hubp = cursor_hubp_pipe(cfg);
    if (cfg.pipe >= kCursorMaxPipes || hubp >= kCursorMaxPipes || cfg.width < 1u || cfg.width > kCursorMaxDim ||
        cfg.height < 1u || cfg.height > kCursorMaxDim || !hw.wrSeg2 || (visibilityChanged && !hw.rdSeg2)) return false;
    // Bracket CUR_POS / CUR_HOT / CUR_DST_OFF (and any visibility change) inside
    // OTG_MASTER_UPDATE_LOCK with UPDATE_LOCK_STATUS polling so high-refresh VUPDATE
    // never latches torn position vs hotspot coordinates across scanlines.
    const uint32_t lock = otg_reg(cfg.pipe, kSeg2OtgMasterUpdateLock);
    if (!lock_otg_master_update(hw, lock)) return false;
    bool ok = true;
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
            if (ok) ok = cursor_write_visibility(hw, hubp, true, cfg.width);
        }
        if (!cfg.enabled) ok = cursor_write_visibility(hw, hubp, false, cfg.width) && ok;
    }
    const bool unlockOk = hw.wrSeg2(hw.cookie, lock, 0u);
    return ok && unlockOk;
}

inline bool disable_cursor_plane(const CursorHw &hw, uint32_t pipe) {
    if (pipe >= kCursorMaxPipes || !hw.rdSeg2 || !hw.wrSeg2) return false;
    const uint32_t lock = otg_reg(pipe, kSeg2OtgMasterUpdateLock);
    if (!lock_otg_master_update(hw, lock)) return false;
    const bool ok = cursor_set_visibility(hw, pipe, false);
    const bool unlockOk = hw.wrSeg2(hw.cookie, lock, 0u);
    return ok && unlockOk;
}

}

#endif
