// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Short-vblank DCN 4.1 P-state guard for VCN 5.0 PowerUpVcn transitions.
// Register offsets and field bits follow AMD's MIT-licensed Linux headers
// (dcn_4_1_0_offset.h, dcn_4_1_0_sh_mask.h, dcn30_hubbub.c, dcn401_hubbub.h).
#pragma once

#include <stdint.h>

#include "garnet_power_policy_pure.h"

namespace amdgpu::vcn5 {

constexpr uint32_t kDcnNumPipes = 4u;

// DMU Segment 1 (BASE_IDX 1, default 0x00c0) DP DTO pixel clock registers.
constexpr uint32_t kSeg1OtgPixRateDiv   = 0x006fu;
constexpr uint32_t kSeg1Otg0PixRateCntl = 0x0080u;
constexpr uint32_t kSeg1DpDto0Phase     = 0x0081u;
constexpr uint32_t kSeg1DpDto0Modulo    = 0x0082u;
constexpr uint32_t kSeg1OtgPixStride    = 0x0004u;
constexpr uint32_t kDpDtoActiveMask     = 0x00001090u;

// DMU Segment 2 (BASE_IDX 2, default 0x34c0) DCHUBBUB / HUBPREQ / OTG registers.
// All offsets fall inside dcn41_allow_ranges.h ([0x392f..0x3de1], [0x4f8a..0x51e1]).
constexpr uint32_t kSeg2DramStateCntl   = 0x04fcu; // regDCHUBBUB_ARB_DRAM_STATE_CNTL (abs 0x39bc)
constexpr uint32_t kSeg2UclkPstateWmA   = 0x050au; // regDCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_A
constexpr uint32_t kSeg2HubpReq0RefPix  = 0x0654u; // regHUBPREQ0_REF_FREQ_TO_PIX_FREQ (stride 0x00dc)
constexpr uint32_t kSeg2HubpStride      = 0x00dcu;
constexpr uint32_t kSeg2Otg0HTotal      = 0x1b2au;
constexpr uint32_t kSeg2Otg0VTotal      = 0x1b2fu;
constexpr uint32_t kSeg2Otg0VTotalCtrl  = 0x1b33u; // regOTG0_OTG_V_TOTAL_CONTROL (abs 0x4ff3)
constexpr uint32_t kSeg2Otg0VBlankSE    = 0x1b38u;
constexpr uint32_t kSeg2Otg0Control     = 0x1b43u;
constexpr uint32_t kSeg2OtgStride       = 0x0080u;
constexpr uint32_t kOtgMasterEnMask     = 0x00000001u;
constexpr uint32_t kOtgVrrActiveMask    = 0x00000003u; // OTG_V_TOTAL_MIN_SEL | OTG_V_TOTAL_MAX_SEL

// DCHUBBUB_ARB_DRAM_STATE_CNTL allow-pstate force fields (dcn_4_1_0_sh_mask.h):
//   bit 4 (0x10): DCHUBBUB_ARB_ALLOW_PSTATE_CHANGE_FORCE_VALUE  (0 = disallow, 1 = allow)
//   bit 5 (0x20): DCHUBBUB_ARB_ALLOW_PSTATE_CHANGE_FORCE_ENABLE (1 = force active)
constexpr uint32_t kAllowPstateForceValueBit  = 1u << 4;
constexpr uint32_t kAllowPstateForceEnableBit = 1u << 5;
constexpr uint32_t kAllowPstateForceMask      = kAllowPstateForceEnableBit | kAllowPstateForceValueBit;

// DCN 4.01 DCHUB refclk = 50 MHz (dcn4_soc_bb.h); watermark register is 16-bit refclk cycles.
constexpr uint32_t kDchubRefclkMhz       = 50u;
constexpr uint32_t kMaxSaneHwWatermarkUs = 1000u;
constexpr uint32_t kMinSaneRefToPix      = 6554u;    // ~4000 MHz at 50 MHz refclk (U3.19)
constexpr uint32_t kMaxSaneRefToPix      = 1048576u; // ~25 MHz at 50 MHz refclk (U3.19)

constexpr uint32_t dram_state_force_disallow(uint32_t orig) {
    return (orig & ~kAllowPstateForceMask) | kAllowPstateForceEnableBit;
}

constexpr uint32_t dram_state_force_allow(uint32_t orig) {
    return (orig & ~kAllowPstateForceMask) | kAllowPstateForceEnableBit | kAllowPstateForceValueBit;
}

constexpr uint32_t dram_state_clear_force(uint32_t orig) {
    return orig & ~kAllowPstateForceMask;
}

constexpr bool dram_state_is_force_allow(uint32_t reg) {
    return (reg & kAllowPstateForceMask) == kAllowPstateForceMask;
}

// Primary-display UCLK pin / DCHUBBUB_ARB_DRAM_STATE_CNTL (0x39bc) sequencing callbacks.
// Ordering invariant (matches DCN 4.01 clk_mgr):
//   - Pin path:   pin UCLK to top DPM FIRST, then force ALLOW_PSTATE_CHANGE (|= 0x30).
//   - Unpin path: clear force bits (&= ~0x30) FIRST, then unpin UCLK to 0 MHz.
// Callbacks must keep SmuSeq and display leases disjoint (never nested).
struct PrimaryUclkPstateOps {
    void     *ctx { nullptr };
    bool     (*pinUclkTop)(void *ctx) { nullptr };
    bool     (*unpinUclk)(void *ctx) { nullptr };
    void     (*setDalPstateAllow)(void *ctx, bool allow) { nullptr };
    uint32_t (*readDramState)(void *ctx) { nullptr };
    bool     (*writeDramState)(void *ctx, uint32_t val) { nullptr };
};

inline bool pin_uclk_and_force_pstate_allow(const PrimaryUclkPstateOps &ops,
                                            bool alreadyPinned,
                                            uint32_t *beforeOut = nullptr,
                                            uint32_t *afterOut = nullptr) {
    if (!alreadyPinned) {
        if (!ops.pinUclkTop || !ops.pinUclkTop(ops.ctx)) {
            return false;
        }
        if (ops.setDalPstateAllow) {
            ops.setDalPstateAllow(ops.ctx, false);
        }
    }
    if (ops.readDramState && ops.writeDramState) {
        const uint32_t orig = ops.readDramState(ops.ctx);
        if (beforeOut) *beforeOut = orig;
        if (afterOut) *afterOut = orig;
        if (orig != 0xFFFFFFFFu) {
            const uint32_t forced = dram_state_force_allow(orig);
            if (forced != orig && ops.writeDramState(ops.ctx, forced)) {
                if (afterOut) *afterOut = forced;
            }
        }
    }
    return true;
}

inline bool clear_pstate_force_allow(const PrimaryUclkPstateOps &ops,
                                     uint32_t *beforeOut = nullptr,
                                     uint32_t *afterOut = nullptr) {
    if (!ops.readDramState || !ops.writeDramState) {
        return false;
    }
    const uint32_t orig = ops.readDramState(ops.ctx);
    if (beforeOut) *beforeOut = orig;
    if (afterOut) *afterOut = orig;
    if (orig == 0xFFFFFFFFu) {
        return false;
    }
    const uint32_t cleared = dram_state_clear_force(orig);
    if (cleared == orig) {
        return true;
    }
    if (!ops.writeDramState(ops.ctx, cleared)) {
        return false;
    }
    if (afterOut) *afterOut = cleared;
    return true;
}

inline bool clear_pstate_force_and_unpin_uclk(const PrimaryUclkPstateOps &ops,
                                              uint32_t *beforeOut = nullptr,
                                              uint32_t *afterOut = nullptr) {
    if (!clear_pstate_force_allow(ops, beforeOut, afterOut)) {
        return false;
    }
    if (ops.setDalPstateAllow) {
        ops.setDalPstateAllow(ops.ctx, true);
    }
    return ops.unpinUclk && ops.unpinUclk(ops.ctx);
}

constexpr uint32_t pstate_vblank_watermark_us(uint32_t hwUclkWmReg) {
    if (hwUclkWmReg == 0xFFFFFFFFu) {
        return rdna4pwr::kUclkUnpinMinVblankUs;
    }
    const uint32_t hwUs = (hwUclkWmReg & 0xFFFFu) / kDchubRefclkMhz;
    if (hwUs > rdna4pwr::kUclkUnpinMinVblankUs && hwUs <= kMaxSaneHwWatermarkUs) {
        return hwUs;
    }
    return rdna4pwr::kUclkUnpinMinVblankUs;
}

struct PstateGuardHw {
    void     *ctx { nullptr };
    uint32_t (*readSeg1)(void *ctx, uint32_t seg1Off) { nullptr };
    uint32_t (*readSeg2)(void *ctx, uint32_t seg2Off) { nullptr };
    bool     (*writeSeg2)(void *ctx, uint32_t seg2Off, uint32_t val) { nullptr };
    bool     (*pinUclkTop)(void *ctx) { nullptr };
    bool     (*isUclkUnpinned)(void *ctx) { nullptr };
    bool     (*unpinUclk)(void *ctx) { nullptr };
};

struct ShortVblankProbe {
    bool     shortVblank { false };
    bool     anyVrrActive { false };
    uint32_t activePipeMask { 0u };
    uint32_t triggerPipe { 0u };
    uint32_t minVblankUs { 0u };
    uint32_t watermarkUs { rdna4pwr::kUclkUnpinMinVblankUs };
};

// Restore UCLK unpin only when this guard transitioned UCLK from unpinned -> pinned,
// a single non-VRR pipe is active, and its vblank meets PrimaryFb's >= 350 us floor.
constexpr bool should_unpin_uclk_on_restore(bool uclkPinnedByGuard,
                                            const ShortVblankProbe &probe) {
    if (!uclkPinnedByGuard || probe.anyVrrActive) return false;
    if (probe.activePipeMask == 0u ||
        (probe.activePipeMask & (probe.activePipeMask - 1u)) != 0u) {
        return false;
    }
    return probe.minVblankUs >= rdna4pwr::kUclkUnpinMinVblankUs;
}

inline uint64_t read_pipe_pixel_clock_hz(const PstateGuardHw &hw, uint32_t pipe) {
    if (pipe >= kDcnNumPipes) return 0ull;
    if (hw.readSeg1) {
        const uint32_t ctrl   = hw.readSeg1(hw.ctx, kSeg1Otg0PixRateCntl + pipe * kSeg1OtgPixStride);
        const uint32_t div    = hw.readSeg1(hw.ctx, kSeg1OtgPixRateDiv);
        const uint32_t phase  = hw.readSeg1(hw.ctx, kSeg1DpDto0Phase + pipe * kSeg1OtgPixStride);
        const uint32_t modulo = hw.readSeg1(hw.ctx, kSeg1DpDto0Modulo + pipe * kSeg1OtgPixStride);
        if (ctrl != 0xFFFFFFFFu && div != 0xFFFFFFFFu &&
            phase != 0xFFFFFFFFu && modulo != 0xFFFFFFFFu &&
            (ctrl & kDpDtoActiveMask) == kDpDtoActiveMask &&
            modulo != 0u && phase < modulo) {
            const uint64_t intPart = static_cast<uint64_t>((div >> (pipe * 5u + 1u)) & 0xFu);
            const uint64_t hz = intPart * static_cast<uint64_t>(modulo) + static_cast<uint64_t>(phase);
            if (hz > 0ull && hz <= 4000000000ull) {
                return hz;
            }
        }
    }
    if (hw.readSeg2) {
        const uint32_t raw = hw.readSeg2(hw.ctx, kSeg2HubpReq0RefPix + pipe * kSeg2HubpStride);
        if (raw != 0xFFFFFFFFu) {
            const uint32_t refToPix = raw & 0x1FFFFFu;
            if (refToPix >= kMinSaneRefToPix && refToPix <= kMaxSaneRefToPix) {
                const uint64_t hz = (static_cast<uint64_t>(kDchubRefclkMhz) * 1000000ull << 19) / refToPix;
                if (hz > 0ull && hz <= 4000000000ull) {
                    return hz;
                }
            }
        }
    }
    return 0ull;
}

inline ShortVblankProbe probe_short_vblank(const PstateGuardHw &hw) {
    ShortVblankProbe out {};
    if (!hw.readSeg2) return out;

    const uint32_t wmRaw = hw.readSeg2(hw.ctx, kSeg2UclkPstateWmA);
    out.watermarkUs = pstate_vblank_watermark_us(wmRaw);

    for (uint32_t pipe = 0u; pipe < kDcnNumPipes; ++pipe) {
        const uint32_t stride = pipe * kSeg2OtgStride;
        const uint32_t ctrl = hw.readSeg2(hw.ctx, kSeg2Otg0Control + stride);
        if (ctrl == 0xFFFFFFFFu || (ctrl & kOtgMasterEnMask) == 0u) continue;
        out.activePipeMask |= (1u << pipe);

        const uint32_t vTotCtrl = hw.readSeg2(hw.ctx, kSeg2Otg0VTotalCtrl + stride);
        if (vTotCtrl == 0xFFFFFFFFu || (vTotCtrl & kOtgVrrActiveMask) != 0u) {
            out.anyVrrActive = true;
        }

        const uint32_t hTotRaw = hw.readSeg2(hw.ctx, kSeg2Otg0HTotal + stride);
        const uint32_t vTotRaw = hw.readSeg2(hw.ctx, kSeg2Otg0VTotal + stride);
        const uint32_t vBlkRaw = hw.readSeg2(hw.ctx, kSeg2Otg0VBlankSE + stride);
        if (hTotRaw == 0xFFFFFFFFu || vTotRaw == 0xFFFFFFFFu || vBlkRaw == 0xFFFFFFFFu) continue;

        const uint32_t hTotal = (hTotRaw & 0x7FFFu) + 1u;
        const uint32_t vTotal = (vTotRaw & 0x7FFFu) + 1u;
        const uint32_t vBlankStart = vBlkRaw & 0x7FFFu;
        const uint32_t vBlankEnd   = (vBlkRaw >> 16) & 0x7FFFu;
        if (vBlankStart <= vBlankEnd) continue;
        const uint32_t vActive = vBlankStart - vBlankEnd;
        if (vTotal <= vActive) continue;

        const uint64_t pclkHz = read_pipe_pixel_clock_hz(hw, pipe);
        if (pclkHz == 0ull) continue;

        const uint32_t vbUs = rdna4pwr::vblank_us(vActive, vTotal, hTotal, pclkHz);
        if (vbUs > 0u && vbUs < out.watermarkUs) {
            if (!out.shortVblank || vbUs < out.minVblankUs) {
                out.shortVblank = true;
                out.triggerPipe = pipe;
                out.minVblankUs = vbUs;
            }
        }
    }
    return out;
}

// Scoped guard around PPSMC::PowerUpVcn / PowerDownVcn: when any active OTG has short
// vblank, pins UCLK to top DPM first and (only after UCLK pin is confirmed) forces
// DCHUBBUB_ARB_DRAM_STATE_CNTL ALLOW_PSTATE_CHANGE=1 so SMU 14.0.x PMFW's VCN PG handshake
// completes without deadlocking on short-vblank TTU keepout or triggering a DRAM clock switch.
class ScopedPowerUpPstateGuard {
public:
    explicit ScopedPowerUpPstateGuard(const PstateGuardHw &hw) : hw_(hw) {
        if (!hw_.readSeg2) return;
        probe_ = probe_short_vblank(hw_);
        if (!probe_.shortVblank) return;

        const bool wasUnpinned = (hw_.isUclkUnpinned != nullptr) && hw_.isUclkUnpinned(hw_.ctx);
        if (hw_.pinUclkTop) {
            uclkPinAttempted_ = true;
            uclkPinned_ = hw_.pinUclkTop(hw_.ctx);
        }
        uclkPinnedByGuard_ = wasUnpinned && uclkPinned_;

        const uint32_t orig = hw_.readSeg2(hw_.ctx, kSeg2DramStateCntl);
        if (orig != 0xFFFFFFFFu) {
            savedReg_ = orig;
            guardedReg_ = orig;
            // Only force-ALLOW once UCLK is confirmed pinned so PMFW cannot switch UCLK mid-active.
            if (uclkPinned_ && hw_.writeSeg2) {
                const uint32_t forced = dram_state_force_allow(orig);
                if (forced != orig && hw_.writeSeg2(hw_.ctx, kSeg2DramStateCntl, forced)) {
                    guardedReg_ = forced;
                    regRestorable_ = true;
                }
            }
        }
        engaged_ = true;
    }

    ~ScopedPowerUpPstateGuard() { restore(); }

    ScopedPowerUpPstateGuard(const ScopedPowerUpPstateGuard &) = delete;
    ScopedPowerUpPstateGuard &operator=(const ScopedPowerUpPstateGuard &) = delete;

    void restore() {
        // Restore DCHUBBUB_ARB_DRAM_STATE_CNTL before unpinning UCLK so PMFW cannot
        // switch DRAM clocks while ALLOW_PSTATE_CHANGE is still forced.
        if (regRestorable_ && hw_.writeSeg2) {
            (void)hw_.writeSeg2(hw_.ctx, kSeg2DramStateCntl, savedReg_);
            regRestorable_ = false;
        }
        // Never unpin UCLK if PrimaryFb already owned force-ALLOW (0x30) on entry.
        if (!dram_state_is_force_allow(savedReg_) &&
            should_unpin_uclk_on_restore(uclkPinnedByGuard_, probe_) && hw_.unpinUclk) {
            uclkUnpinAttempted_ = true;
            uclkUnpinned_ = hw_.unpinUclk(hw_.ctx);
            uclkPinnedByGuard_ = false;
        }
    }

    bool engaged() const { return engaged_; }
    bool regModified() const { return regRestorable_; }
    bool uclkPinAttempted() const { return uclkPinAttempted_; }
    bool uclkPinned() const { return uclkPinned_; }
    bool uclkPinnedByGuard() const { return uclkPinnedByGuard_; }
    bool uclkUnpinAttempted() const { return uclkUnpinAttempted_; }
    bool uclkUnpinned() const { return uclkUnpinned_; }
    uint32_t savedReg() const { return savedReg_; }
    uint32_t guardedReg() const { return guardedReg_; }
    const ShortVblankProbe &probe() const { return probe_; }

private:
    PstateGuardHw    hw_ {};
    ShortVblankProbe probe_ {};
    uint32_t         savedReg_ { 0u };
    uint32_t         guardedReg_ { 0u };
    bool             engaged_ { false };
    bool             regRestorable_ { false };
    bool             uclkPinAttempted_ { false };
    bool             uclkPinned_ { false };
    bool             uclkPinnedByGuard_ { false };
    bool             uclkUnpinAttempted_ { false };
    bool             uclkUnpinned_ { false };
};

} // namespace amdgpu::vcn5
