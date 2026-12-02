// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_disp_pure.h: Pure display latch, ABI 6 ops shape, vblank timing
// arithmetic, vramstat admission (action 108), and WindowServer close-disarm
// / reload-window policy.

#pragma once

#include <stdint.h>

#include "../GarnetMetalOps.h"
#include "garnet_boot_default_pure.h"
#include "garnet_latch_pure.h"

namespace rdna4m6 {
constexpr uint32_t kInstDp   = 0u;
constexpr uint32_t kInstMonA = 1u;
constexpr uint32_t kInstMonB = 2u;
constexpr uint32_t otg_of_inst(uint32_t inst) { return inst <= 2u ? inst : 0u; }
} // namespace rdna4m6

namespace rdna4disp {

using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

constexpr uint32_t kOk          = 0u;
constexpr uint32_t kBadArg      = 1u;
constexpr uint32_t kNotReady    = 2u;
constexpr uint32_t kHung        = 3u;
constexpr uint32_t kNoPipe      = 4u;

constexpr uint32_t kActVramStat = 108u;

constexpr uint32_t kNeedFacts   = 0x1Fu;

enum AutoDisarmCause : uint32_t {
    kAdNone    = 0u,
    kAdWsClose = 1u,
    kAdHung    = 2u,
    kAdCrash   = 3u,
};

constexpr uint32_t latch_value(bool present, uint32_t val) {
    return garnetboot::on_unless_zero(present, val) ? kLatchOn : kLatchOff;
}

constexpr bool latch_is_on(uint32_t latch) {
    return latch == kLatchOn;
}

struct OpsShape {
    uint32_t abi;
    uint32_t size;
    uint32_t dispFlags;
};

constexpr OpsShape ops_shape(bool dispOn) {
    return OpsShape{ GARNET_METAL_ABI, GARNET_METAL_OPS_V6, dispOn ? GARNET_DISP_F_ON : 0u };
}

constexpr bool is_pipe_verb(uint32_t action) {
    return action >= 83u && action <= 87u;
}

constexpr bool is_new_action(uint32_t action) {
    return action == kActVramStat;
}

constexpr bool action_admitted(bool latchOn, uint32_t action) {
    return latchOn && (is_pipe_verb(action) || action == kActVramStat);
}

constexpr bool verb_args_ok(uint32_t action, uint64_t arg) {
    return (action == kActVramStat && arg == 0ull) ||
           (is_pipe_verb(action) && arg <= 2ull);
}

constexpr bool native_exempt(bool latchOn, uint32_t action, uint64_t arg) {
    return action_admitted(latchOn, action) && verb_args_ok(action, arg);
}

constexpr bool ws_close_disarms(bool latchOn, bool closingIsWsSession) { return latchOn && closingIsWsSession; }

// ---- Vblank period & next-vblank delay arithmetic (pure integer, no __udivti3) --
constexpr uint64_t muldiv64_floor(uint64_t a, uint64_t b, uint64_t d) {
    if (d == 0ull || a == 0ull || b == 0ull) return 0ull;
    const unsigned __int128 prod = static_cast<unsigned __int128>(a) * static_cast<unsigned __int128>(b);
    uint64_t hi = static_cast<uint64_t>(prod >> 64);
    uint64_t lo = static_cast<uint64_t>(prod);
    if (hi == 0ull) return lo / d;
    if (hi >= d) return ~0ull;
    uint64_t q = 0ull;
    uint64_t r = hi;
    for (int i = 63; i >= 0; --i) {
        const bool msb = (r >> 63) != 0ull;
        r = (r << 1) | ((lo >> i) & 1ull);
        if (msb || r >= d) {
            r -= d;
            q |= (1ull << i);
        }
    }
    return q;
}

constexpr uint64_t vbl_period_ns(uint32_t hTot, uint32_t vTot, uint64_t pixHz) {
    if (hTot == 0u || vTot == 0u || pixHz == 0ull) return 0ull;
    const uint64_t pixels = static_cast<uint64_t>(hTot) * static_cast<uint64_t>(vTot);
    if (pixels == 0ull) return 0ull;
    const uint64_t ns = muldiv64_floor(pixels, 1000000000ull, pixHz);
    if (ns < 2000000ull || ns > 100000000ull) return 0ull; // Plausible 10 Hz..500 Hz
    return ns;
}

constexpr bool vbl_delay_ns(uint32_t vPos, uint32_t hPos, uint32_t vBlankStart,
                            uint32_t hTot, uint32_t vTot, uint64_t periodNs,
                            uint64_t *delayOut) {
    if (delayOut == nullptr || hTot == 0u || vTot == 0u || periodNs == 0ull) return false;
    if (vPos >= vTot || hPos >= hTot || vBlankStart >= vTot) return false;
    const uint64_t totalPx = static_cast<uint64_t>(hTot) * static_cast<uint64_t>(vTot);
    const uint64_t curPx   = static_cast<uint64_t>(vPos) * static_cast<uint64_t>(hTot) + static_cast<uint64_t>(hPos);
    const uint64_t vbsPx   = static_cast<uint64_t>(vBlankStart) * static_cast<uint64_t>(hTot);
    const uint64_t remPx   = (curPx <= vbsPx) ? (vbsPx - curPx) : (totalPx - curPx + vbsPx);
    *delayOut = muldiv64_floor(remPx, periodNs, totalPx);
    return true;
}

// ---- Reload / close-disarm state structures --------------------------------
constexpr uint64_t kReloadWindowNs = 10000000000ull; // 10 s WindowServer reload tolerance

struct PipeProbe {
    bool     accelOk    { false };
    bool     dmReadable { false };
    bool     havePipe   { false };
    bool     classOurs  { false };
    bool     traced     { false };
    bool     backAccel  { false };
    bool     backDm     { false };
    bool     backFb     { false };
    bool     fbOurs     { false };
    uint32_t count      { 0u };
};

struct MdCache {
    uint64_t md[4] {};
    uint32_t count { 0u };
};

struct CrashGuard {
    uint32_t n      { 0u };
    uint64_t lastNs { 0ull };
};

struct ReloadWin {
    uint32_t state     { 0u }; // 0 = closed, 1 = open, 2 = tolerated close seen
    uint64_t openedNs  { 0ull };
    uint32_t tolerated { 0u };
};

struct ModeChangeWin {
    bool     active   { false };
    uint64_t openedNs { 0ull };
};

struct Ival {
    uint64_t lastNs { 0ull };
};

} // namespace rdna4disp
