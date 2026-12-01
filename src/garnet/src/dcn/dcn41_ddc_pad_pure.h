#ifndef DCN41_DDC_PAD_PURE_H
#define DCN41_DDC_PAD_PURE_H

#include <stdint.h>

namespace rdna4ddcpad {

constexpr uint8_t kMaxDdcLines = 4;
constexpr uint32_t kSeg2GpioDdc1Mask = 0x28d0u;
constexpr uint32_t kGpioDdcClkPdEn = 0x10u;
constexpr uint32_t kGpioDdcDataPdEn = 0x1000u;
constexpr uint32_t kGpioDdcPdEn = 0x1010u;
constexpr uint32_t kGpioDdcAuxPadMode = 0x10000u;
constexpr uint32_t kSeg2GpioAuxCtrl5 = 0x291du;
constexpr uint32_t kSeg2PhyAuxCntl = 0x28ffu;

struct DdcPadHw {
    void *cookie = nullptr;
    uint32_t (*rdSeg2)(void *, uint32_t) = nullptr;
    bool (*wrSeg2)(void *, uint32_t, uint32_t) = nullptr;
    void (*sleepMs)(void *, uint32_t) = nullptr;
};

constexpr uint32_t ddc_mask_reg(uint8_t line) { return kSeg2GpioDdc1Mask + 4u * line; }
constexpr uint32_t ddc_i2c_mode_bit(uint8_t line) { return 1u << (12u + line); }
constexpr uint32_t aux_rxsel_shift(uint8_t line) { return 10u + 2u * line; }

inline bool is_ddc_pad_aux(const DdcPadHw &hw, uint8_t line, bool *outIsAux) {
    if (line >= kMaxDdcLines || !hw.rdSeg2 || !outIsAux) return false;
    const uint32_t mask = hw.rdSeg2(hw.cookie, ddc_mask_reg(line));
    if (mask == UINT32_MAX) return false;
    *outIsAux = (mask & kGpioDdcAuxPadMode) != 0u;
    return true;
}

// Build unique DDC line probe order: exactLine alone if 0..3, else hpdHint, linkHint, then remaining 0..3.
inline uint32_t build_ddc_probe_order(uint32_t hpdHint, uint32_t linkHint, int32_t exactLine,
                                      uint32_t out[kMaxDdcLines]) {
    if (exactLine >= 0 && exactLine < static_cast<int32_t>(kMaxDdcLines)) {
        out[0] = static_cast<uint32_t>(exactLine);
        return 1u;
    }
    uint32_t count = 0u;
    auto push = [&](uint32_t line) {
        if (line >= kMaxDdcLines) return;
        for (uint32_t i = 0u; i < count; ++i) {
            if (out[i] == line) return;
        }
        out[count++] = line;
    };
    push(hpdHint);
    push(linkHint);
    for (uint32_t line = 0u; line < kMaxDdcLines; ++line) push(line);
    return count;
}

inline bool set_ddc_pad_mode(const DdcPadHw &hw, uint8_t line, bool i2cMode) {
    if (line >= kMaxDdcLines || !hw.rdSeg2 || !hw.wrSeg2) return false;
    const uint32_t maskReg = ddc_mask_reg(line);
    uint32_t mask = hw.rdSeg2(hw.cookie, maskReg);
    if (mask == UINT32_MAX) return false;

    if (!i2cMode) {
        if (!(mask & kGpioDdcAuxPadMode) && !hw.wrSeg2(hw.cookie, maskReg, mask | kGpioDdcAuxPadMode))
            return false;
        uint32_t ctrl = hw.rdSeg2(hw.cookie, kSeg2GpioAuxCtrl5);
        if (ctrl == UINT32_MAX) return false;
        return hw.wrSeg2(hw.cookie, kSeg2GpioAuxCtrl5, ctrl & ~ddc_i2c_mode_bit(line));
    }

    if ((mask & kGpioDdcPdEn) != kGpioDdcPdEn) {
        if (!hw.wrSeg2(hw.cookie, maskReg, mask | kGpioDdcPdEn)) return false;
        if (hw.sleepMs) hw.sleepMs(hw.cookie, 3u);
    }
    mask = hw.rdSeg2(hw.cookie, maskReg);
    if (mask == UINT32_MAX) return false;
    if (mask & kGpioDdcAuxPadMode) {
        if (hw.sleepMs) hw.sleepMs(hw.cookie, 2u);
        mask = hw.rdSeg2(hw.cookie, maskReg);
        if (mask == UINT32_MAX) return false;
        if (!hw.wrSeg2(hw.cookie, maskReg, mask & ~kGpioDdcAuxPadMode)) return false;
    }
    uint32_t ctrl = hw.rdSeg2(hw.cookie, kSeg2GpioAuxCtrl5);
    if (ctrl == UINT32_MAX || !hw.wrSeg2(hw.cookie, kSeg2GpioAuxCtrl5, ctrl | ddc_i2c_mode_bit(line)))
        return false;
    uint32_t phy = hw.rdSeg2(hw.cookie, kSeg2PhyAuxCntl);
    if (phy == UINT32_MAX) return false;
    const uint32_t shift = aux_rxsel_shift(line);
    phy = (phy & ~(3u << shift)) | (1u << shift);
    return hw.wrSeg2(hw.cookie, kSeg2PhyAuxCntl, phy);
}

}

#endif
