// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_hdr_refwhite_pure.h: Per-display HDR10 SDR reference-white policy,
// boot-arg parsing, UserClient request validation, and locked-HDR brightness
// slider mapping.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "../GarnetUserClientABI.h"
#include "dcn41_gamma_pure.h"

namespace rdna4hdr {

constexpr uint32_t kMaxHeads = RDNA4_HDR_REFWHITE_MAX_HEADS;

// Boot-arg `garnet-hdr-refwhite=<nits>`: 0 / absent = default 203 nits (BYPASS);
// non-zero values clamp safely to [80..1000] nits.
constexpr uint32_t boot_arg_refwhite_nits(bool present, uint32_t rawVal) {
    if (!present || rawVal == 0u) {
        return 0u;
    }
    if (rawVal < DCN41_HDR_REFWHITE_MIN_NITS) {
        return DCN41_HDR_REFWHITE_MIN_NITS;
    }
    if (rawVal > DCN41_HDR_REFWHITE_MAX_NITS) {
        return DCN41_HDR_REFWHITE_MAX_NITS;
    }
    return rawVal;
}

// Boot-arg `garnet-hdr-slider=<0|1|2>`:
//   0 = disabled (kill-switch)
//   1 / absent = auto (bridge ONLY when hdr10Active && hdrBrightnessLocked; default)
//   2 = force (always bridge in HDR10 even if VCP 0x10 is unlocked; SDR DDC stays isolated)
constexpr uint32_t boot_arg_hdr_slider_mode(bool present, uint32_t rawVal) {
    if (!present) {
        return RDNA4_HDR_SLIDER_MODE_AUTO;
    }
    if (rawVal == RDNA4_HDR_SLIDER_MODE_OFF) {
        return RDNA4_HDR_SLIDER_MODE_OFF;
    }
    if (rawVal == RDNA4_HDR_SLIDER_MODE_FORCE) {
        return RDNA4_HDR_SLIDER_MODE_FORCE;
    }
    return RDNA4_HDR_SLIDER_MODE_AUTO;
}

constexpr bool boot_arg_hdr_slider_enabled(bool present, uint32_t rawVal) {
    return boot_arg_hdr_slider_mode(present, rawVal) != RDNA4_HDR_SLIDER_MODE_OFF;
}

constexpr bool boot_arg_hdr_slider_forced(bool present, uint32_t rawVal) {
    return boot_arg_hdr_slider_mode(present, rawVal) == RDNA4_HDR_SLIDER_MODE_FORCE;
}

// Strict UserClient validation: accept ABI v1/v8, zero reserved flags, valid display target,
// and 0 (reset to 203 BYPASS) or [80..1000] nits.
inline bool validate_uc_request(const RDNA4HdrRefWhiteRequest &req) {
    if (req.version != RDNA4_HDR_REFWHITE_ABI_VERSION &&
        req.version != RDNA4_UC_ABI_VERSION) {
        return false;
    }
    if (req.flags != 0u) {
        return false;
    }
    if (req.display_index >= kMaxHeads &&
        req.display_index != RDNA4_HDR_REFWHITE_DISP_ALL) {
        return false;
    }
    return dcn41_hdr_refwhite_request_valid(req.ref_white_nits);
}

// Pick a macOS 16-notch-aligned slider anchor for exact 203-nit BYPASS reachability.
inline uint16_t slider_anchor_for_range(uint16_t maxVal, uint32_t sliderMaxNits) {
    if (maxVal < 2u) {
        return maxVal;
    }
    const uint32_t effMax = (sliderMaxNits > DCN41_HDR_REFWHITE_DEFAULT_NITS)
                                ? sliderMaxNits
                                : DCN41_HDR_SLIDER_MAX_DEFAULT_NITS;
    const uint32_t span = effMax - DCN41_HDR_REFWHITE_MIN_NITS;
    const uint32_t lowSpan = DCN41_HDR_REFWHITE_DEFAULT_NITS - DCN41_HDR_REFWHITE_MIN_NITS;
    uint32_t notch = (16u * lowSpan + (span / 2u)) / span;
    if (notch < 1u) notch = 1u;
    if (notch > 15u) notch = 15u;
    uint32_t anchor = (notch * static_cast<uint32_t>(maxVal) + 8u) / 16u;
    if (anchor < 1u) anchor = 1u;
    if (anchor >= static_cast<uint32_t>(maxVal)) anchor = static_cast<uint32_t>(maxVal) - 1u;
    return static_cast<uint16_t>(anchor);
}

// Map macOS brightness slider value [0..maxVal] -> HDR SDR reference white [80..sliderMaxNits],
// hitting exact 203 nits (BYPASS) at slider_anchor_for_range().
inline uint32_t slider_to_refwhite_nits(uint16_t value, uint16_t maxVal, uint32_t sliderMaxNits) {
    const uint32_t effMax = (sliderMaxNits > DCN41_HDR_REFWHITE_DEFAULT_NITS &&
                             sliderMaxNits <= DCN41_HDR_REFWHITE_MAX_NITS)
                                ? sliderMaxNits
                                : DCN41_HDR_SLIDER_MAX_DEFAULT_NITS;
    if (maxVal == 0u) {
        return DCN41_HDR_REFWHITE_DEFAULT_NITS;
    }
    const uint16_t v = (value > maxVal) ? maxVal : value;
    if (v == 0u) {
        return DCN41_HDR_REFWHITE_MIN_NITS;
    }
    if (v == maxVal) {
        return effMax;
    }
    if (maxVal == 1u) {
        return effMax;
    }
    const uint16_t anchor = slider_anchor_for_range(maxVal, effMax);
    if (v == anchor) {
        return DCN41_HDR_REFWHITE_DEFAULT_NITS;
    }
    if (v < anchor) {
        const uint32_t lowSpan = DCN41_HDR_REFWHITE_DEFAULT_NITS - DCN41_HDR_REFWHITE_MIN_NITS;
        const uint32_t nits = DCN41_HDR_REFWHITE_MIN_NITS +
                              (static_cast<uint32_t>(v) * lowSpan + (static_cast<uint32_t>(anchor) / 2u)) /
                                  static_cast<uint32_t>(anchor);
        return dcn41_hdr_refwhite_clamp(nits);
    }
    const uint32_t hiSpan = effMax - DCN41_HDR_REFWHITE_DEFAULT_NITS;
    const uint32_t hiSteps = static_cast<uint32_t>(maxVal - anchor);
    const uint32_t nits = DCN41_HDR_REFWHITE_DEFAULT_NITS +
                          (static_cast<uint32_t>(v - anchor) * hiSpan + (hiSteps / 2u)) / hiSteps;
    return dcn41_hdr_refwhite_clamp(nits);
}

// Inverse mapping: HDR SDR reference white -> macOS brightness slider value [0..maxVal].
// Exact round-trip at 80, 203, and sliderMaxNits.
inline uint16_t refwhite_nits_to_slider(uint32_t nits, uint16_t maxVal, uint32_t sliderMaxNits) {
    const uint32_t effMax = (sliderMaxNits > DCN41_HDR_REFWHITE_DEFAULT_NITS &&
                             sliderMaxNits <= DCN41_HDR_REFWHITE_MAX_NITS)
                                ? sliderMaxNits
                                : DCN41_HDR_SLIDER_MAX_DEFAULT_NITS;
    if (maxVal == 0u) {
        return 0u;
    }
    const uint32_t eff = dcn41_hdr_refwhite_clamp(nits);
    if (eff <= DCN41_HDR_REFWHITE_MIN_NITS) {
        return 0u;
    }
    if (eff >= effMax) {
        return maxVal;
    }
    if (maxVal == 1u) {
        return (eff >= DCN41_HDR_REFWHITE_DEFAULT_NITS) ? 1u : 0u;
    }
    const uint16_t anchor = slider_anchor_for_range(maxVal, effMax);
    if (eff == DCN41_HDR_REFWHITE_DEFAULT_NITS) {
        return anchor;
    }
    if (eff < DCN41_HDR_REFWHITE_DEFAULT_NITS) {
        const uint32_t lowSpan = DCN41_HDR_REFWHITE_DEFAULT_NITS - DCN41_HDR_REFWHITE_MIN_NITS;
        const uint32_t val = ((eff - DCN41_HDR_REFWHITE_MIN_NITS) * static_cast<uint32_t>(anchor) +
                              (lowSpan / 2u)) /
                             lowSpan;
        return static_cast<uint16_t>((val >= anchor) ? (anchor - 1u) : val);
    }
    const uint32_t hiSpan = effMax - DCN41_HDR_REFWHITE_DEFAULT_NITS;
    const uint32_t hiSteps = static_cast<uint32_t>(maxVal - anchor);
    const uint32_t val = static_cast<uint32_t>(anchor) +
                         ((eff - DCN41_HDR_REFWHITE_DEFAULT_NITS) * hiSteps + (hiSpan / 2u)) /
                             hiSpan;
    if (val <= static_cast<uint32_t>(anchor)) {
        return static_cast<uint16_t>(anchor + 1u);
    }
    return static_cast<uint16_t>((val > static_cast<uint32_t>(maxVal)) ? maxVal : val);
}

struct HeadPolicy {
    bool online = false;
    bool hdrActive = false;
    bool sliderLocked = false;
    bool hasLiveOverride = false;
    uint32_t liveOverrideNits = DCN41_HDR_REFWHITE_DEFAULT_NITS;
    uint32_t source = RDNA4_HDR_REFWHITE_SRC_DEFAULT;
    uint32_t metaMaxLumNits = 0u;
    uint8_t ctaMaxLumCode = 0u;
};

struct PolicyTable {
    uint32_t bootArgNits = 0u; // 0 = unset, else [80..1000]
    uint32_t sliderMode = RDNA4_HDR_SLIDER_MODE_AUTO;
    HeadPolicy heads[kMaxHeads] {};

    bool slider_allowed() const {
        return sliderMode != RDNA4_HDR_SLIDER_MODE_OFF;
    }

    bool slider_forced() const {
        return sliderMode == RDNA4_HDR_SLIDER_MODE_FORCE;
    }

    void configure_boot(uint32_t bootNits, uint32_t mode) {
        bootArgNits = (bootNits == 0u) ? 0u : dcn41_hdr_refwhite_clamp(bootNits);
        sliderMode = (mode == RDNA4_HDR_SLIDER_MODE_OFF)
                         ? RDNA4_HDR_SLIDER_MODE_OFF
                         : ((mode == RDNA4_HDR_SLIDER_MODE_FORCE) ? RDNA4_HDR_SLIDER_MODE_FORCE
                                                                  : RDNA4_HDR_SLIDER_MODE_AUTO);
        for (uint32_t i = 0u; i < kMaxHeads; ++i) {
            if (!heads[i].hasLiveOverride) {
                heads[i].source = (bootArgNits != 0u) ? RDNA4_HDR_REFWHITE_SRC_BOOTARG
                                                      : RDNA4_HDR_REFWHITE_SRC_DEFAULT;
            }
        }
    }

    uint32_t effective_nits(uint32_t dispIdx) const {
        if (dispIdx >= kMaxHeads) {
            return (bootArgNits != 0u) ? bootArgNits : DCN41_HDR_REFWHITE_DEFAULT_NITS;
        }
        const HeadPolicy &h = heads[dispIdx];
        if (h.hasLiveOverride) {
            return dcn41_hdr_refwhite_clamp(h.liveOverrideNits);
        }
        return (bootArgNits != 0u) ? bootArgNits : DCN41_HDR_REFWHITE_DEFAULT_NITS;
    }

    uint32_t configured_nits(uint32_t dispIdx) const {
        if (dispIdx >= kMaxHeads) {
            return bootArgNits;
        }
        const HeadPolicy &h = heads[dispIdx];
        if (h.hasLiveOverride) {
            return (h.source == RDNA4_HDR_REFWHITE_SRC_DEFAULT &&
                    h.liveOverrideNits == DCN41_HDR_REFWHITE_DEFAULT_NITS)
                       ? 0u
                       : dcn41_hdr_refwhite_clamp(h.liveOverrideNits);
        }
        return bootArgNits;
    }

    uint32_t peak_nits(uint32_t dispIdx) const {
        if (dispIdx >= kMaxHeads) {
            return DCN41_HDR_PEAK_DEFAULT_NITS;
        }
        const HeadPolicy &h = heads[dispIdx];
        return dcn41_hdr_resolve_peak_nits(h.metaMaxLumNits, h.ctaMaxLumCode,
                                           effective_nits(dispIdx));
    }

    uint32_t slider_max_nits(uint32_t dispIdx) const {
        if (dispIdx >= kMaxHeads) {
            return DCN41_HDR_SLIDER_MAX_DEFAULT_NITS;
        }
        const HeadPolicy &h = heads[dispIdx];
        return dcn41_hdr_resolve_slider_max_nits(h.metaMaxLumNits, h.ctaMaxLumCode);
    }

    void note_head_state(uint32_t dispIdx, bool online, bool hdrActive,
                         uint32_t metaMaxLumNits, uint8_t ctaMaxLumCode) {
        if (dispIdx >= kMaxHeads) return;
        HeadPolicy &h = heads[dispIdx];
        h.online = online;
        h.hdrActive = hdrActive;
        h.metaMaxLumNits = metaMaxLumNits;
        h.ctaMaxLumCode = ctaMaxLumCode;
        if (!online || !hdrActive) {
            h.sliderLocked = false;
        }
    }

    void note_slider_locked(uint32_t dispIdx, bool locked) {
        if (dispIdx >= kMaxHeads) return;
        heads[dispIdx].sliderLocked = locked && heads[dispIdx].hdrActive;
    }

    // Apply validated live or slider request for display_index (0..3 or 0xFF = all).
    bool apply_live_set(uint32_t displayIndex, uint32_t requestedNits, uint32_t source) {
        if ((displayIndex >= kMaxHeads && displayIndex != RDNA4_HDR_REFWHITE_DISP_ALL) ||
            !dcn41_hdr_refwhite_request_valid(requestedNits)) {
            return false;
        }
        const uint32_t start = (displayIndex == RDNA4_HDR_REFWHITE_DISP_ALL) ? 0u : displayIndex;
        const uint32_t end = (displayIndex == RDNA4_HDR_REFWHITE_DISP_ALL) ? kMaxHeads : (displayIndex + 1u);
        for (uint32_t i = start; i < end; ++i) {
            HeadPolicy &h = heads[i];
            h.hasLiveOverride = true;
            if (requestedNits == 0u) {
                h.liveOverrideNits = DCN41_HDR_REFWHITE_DEFAULT_NITS;
                h.source = RDNA4_HDR_REFWHITE_SRC_DEFAULT;
            } else {
                h.liveOverrideNits = requestedNits;
                h.source = source;
            }
        }
        return true;
    }

    void fill_uc_state(RDNA4HdrRefWhiteState *out) const {
        if (!out) return;
        out->version = RDNA4_HDR_REFWHITE_ABI_VERSION;
        out->boot_arg_nits = bootArgNits;
        out->slider_allowed = sliderMode;
        out->head_count = kMaxHeads;
        for (uint32_t i = 0u; i < kMaxHeads; ++i) {
            const HeadPolicy &h = heads[i];
            RDNA4HdrRefWhiteHeadState &dst = out->heads[i];
            const uint32_t eff = effective_nits(i);
            dst.display_index = i;
            dst.online = h.online ? 1u : 0u;
            dst.hdr_active = h.hdrActive ? 1u : 0u;
            dst.effective_nits = eff;
            dst.configured_nits = configured_nits(i);
            dst.peak_nits = peak_nits(i);
            dst.slider_max_nits = slider_max_nits(i);
            dst.source = h.hasLiveOverride
                             ? h.source
                             : ((bootArgNits != 0u) ? RDNA4_HDR_REFWHITE_SRC_BOOTARG
                                                    : RDNA4_HDR_REFWHITE_SRC_DEFAULT);
            uint32_t flags = 0u;
            if (h.hdrActive) flags |= RDNA4_HDR_REFWHITE_FLAG_HDR_ACTIVE;
            if (sliderMode != RDNA4_HDR_SLIDER_MODE_OFF) flags |= RDNA4_HDR_REFWHITE_FLAG_SLIDER_ENABLED;
            if (sliderMode == RDNA4_HDR_SLIDER_MODE_FORCE) flags |= RDNA4_HDR_REFWHITE_FLAG_SLIDER_FORCED;
            if (h.sliderLocked) flags |= RDNA4_HDR_REFWHITE_FLAG_SLIDER_LOCKED;
            if (h.online) flags |= RDNA4_HDR_REFWHITE_FLAG_ONLINE;
            if (h.hdrActive && eff != DCN41_HDR_REFWHITE_DEFAULT_NITS) {
                flags |= RDNA4_HDR_REFWHITE_FLAG_LUT_ACTIVE;
            }
            dst.flags = flags;
            dst.reserved = 0u;
        }
    }
};

}  // namespace rdna4hdr
