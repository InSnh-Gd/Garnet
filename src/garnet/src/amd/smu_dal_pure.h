// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure freestanding DCN 4.01 / SMU 14.0.x DALSMC mailbox policy, DFS clock
// decoding, clock-hold state machine, and FAMS2/CAB parameter encoding.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "GarnetNativeABI.h"

namespace rdna4dal {

// ---- MP1 DALSMC mailbox & DCN4 clock register dword offsets ----
constexpr uint32_t kMp1DalArgOff  = 0x0073u; // MP1_SMN_C2PMSG_51 (BASE_IDX 1)
constexpr uint32_t kMp1DalRespOff = 0x0074u; // MP1_SMN_C2PMSG_52 (BASE_IDX 1)
constexpr uint32_t kMp1DalMsgOff  = 0x008Au; // MP1_SMN_C2PMSG_74 (BASE_IDX 1)

constexpr uint32_t kRegArg        = 0x16273u;
constexpr uint32_t kRegResp       = 0x16274u;
constexpr uint32_t kRegMsg        = 0x1628Au;

constexpr uint32_t kRegPllReq     = 0x16E37u; // CLK0_CLK_PLL_REQ
constexpr uint32_t kRegDfs0       = 0x16E69u; // CLK0_CLK0_DFS_CNTL (DISPCLK)
constexpr uint32_t kRegDfs1       = 0x16E6Cu; // CLK0_CLK1_DFS_CNTL (DPPCLK)
constexpr uint32_t kRegDpRefDfs   = 0x16E6Fu; // CLK0_CLK2_DFS_CNTL (DPREFCLK)

constexpr uint32_t kDmuDentistOff = 0x0064u;  // DENTIST_DISPCLK_CNTL (DMU seg 1)
constexpr uint32_t kRegDentist    = 0x00124u;
constexpr uint32_t kDentistChgDone = 0x00180000u; // DISPCLK_CHG_DONE | DPPCLK_CHG_DONE

constexpr uint32_t kDchubTimerOffset = 0x0527u;   // DCHUBBUB_GLOBAL_TIMER_CNTL (DMU seg 2)
constexpr uint32_t kDchubTimerEnable = 0x00001000u;

constexpr uint32_t resolve_reg(uint32_t segBase, uint32_t off, uint32_t fallback) {
    if (segBase == 0u || segBase == 0xFFFFFFFFu) return fallback;
    return segBase + off;
}

// ---- DALSMC message opcodes (DCN 4.01 / PMFW DALSMC interface) ----
constexpr uint32_t kMsgGetSmuVersion          = 0x02u;
constexpr uint32_t kMsgGetDriverIfVersion     = 0x03u;
constexpr uint32_t kMsgGetMsgHeaderVersion    = 0x04u;
constexpr uint32_t kMsgSetHardMinByFreq       = 0x09u;
constexpr uint32_t kMsgGetDpmFreqByIndex      = 0x0Bu;
constexpr uint32_t kMsgGetDcModeMaxDpmFreq    = 0x0Cu;
constexpr uint32_t kMsgSetCabForUclkPstate    = 0x12u;
constexpr uint32_t kMsgReturnHardMinStatus    = 0x15u;
constexpr uint32_t kMsgSetAlwaysWaitDmcubResp = 0x16u;
constexpr uint32_t kMsgIndicateDrrStatus      = 0x17u;
constexpr uint32_t kMsgSetUclkPstateAllow     = 0x1Au;
constexpr uint32_t kMsgGetNumUmcChannels      = 0x1Cu;

constexpr uint32_t kIndexAll      = 0xFFu;
constexpr uint32_t kDpmMaxLevels  = 16u;

// DALSMC clock domain IDs (PPCLK_*).
constexpr uint32_t kClkSocclk  = 1u;
constexpr uint32_t kClkUclk    = 2u;
constexpr uint32_t kClkFclk    = 3u;
constexpr uint32_t kClkDispclk = 6u;
constexpr uint32_t kClkDppclk  = 7u;
constexpr uint32_t kClkDcfclk  = 9u;
constexpr uint32_t kClkDtbclk  = 10u;

// DALSMC response codes.
constexpr uint32_t kRespOk             = 0x01u;
constexpr uint32_t kRespRejectedBusy   = 0xFCu;
constexpr uint32_t kRespRejectedPrereq = 0xFDu;
constexpr uint32_t kRespUnknownCmd     = 0xFEu;
constexpr uint32_t kRespFailed         = 0xFFu;

inline const char *resp_name(uint32_t resp) {
    switch (resp) {
    case kRespOk:             return "OK";
    case kRespRejectedBusy:   return "RejectedBusy";
    case kRespRejectedPrereq: return "RejectedPrereq";
    case kRespUnknownCmd:     return "UnknownCmd";
    case kRespFailed:         return "Failed";
    case 0u:                  return "None";
    default:                  return "Unknown";
    }
}

// Timing & floor bounds.
constexpr uint32_t kRespWaitUs          = 2000000u; // 2 s mailbox wait bound
constexpr uint32_t kHardminPollUs       = 1000000u; // 1 s ReturnHardMinStatus poll bound
constexpr uint32_t kSnapshotDeadlineUs  = 500000u;  // 500 ms total snapshot budget
constexpr uint32_t kHoldSettleMs        = 500u;
constexpr uint32_t kHoldReleaseVerifyMs = 500u;
constexpr uint32_t kHoldMhz             = 530u;
constexpr uint32_t kRestoreMhz          = 272u;

// Steps & verdicts matching GarnetNativeABI.h.
enum Step : uint32_t {
    kE1b = RDNA4N_DAL_STEP_E1B,
    kE2  = RDNA4N_DAL_STEP_E2,
    kE3  = RDNA4N_DAL_STEP_E3,
    kE4  = RDNA4N_DAL_STEP_E4,
};

enum Verdict : uint32_t {
    kVNone     = 0u,
    kPass      = RDNA4N_DAL_V_PASS,
    kRefused   = RDNA4N_DAL_V_REFUSED,
    kTimeout   = RDNA4N_DAL_V_TIMEOUT,
    kRegressed = RDNA4N_DAL_V_REGRESSED,
    kGlitch    = RDNA4N_DAL_V_GLITCH,
    kDenied    = RDNA4N_DAL_V_DENIED,
    kShort     = RDNA4N_DAL_V_SHORT,
};

inline const char *verdict_name(uint32_t v) {
    switch (v) {
    case kPass:      return "PASS";
    case kRefused:   return "REFUSED";
    case kTimeout:   return "TIMEOUT";
    case kRegressed: return "REGRESSED";
    case kGlitch:    return "GLITCH";
    case kDenied:    return "DENIED";
    case kShort:     return "SHORT";
    default:         return "NONE";
    }
}

// Allowlist / sender refusal reasons.
enum Refuse : uint32_t {
    kAllow       = 0u,
    kRefLevel    = 1u,
    kRefMsg      = 2u,
    kRefClk      = 3u,
    kRefLow      = 4u,
    kRefCap      = 5u,
    kRefNoMax    = 6u,
    kRefAboveMax = 7u,
    kRefParam    = 8u,
    kRefRespZero = 9u,
    kRefNoDevice = 10u,
    kRefNoLock   = 11u,
};

// Pre-gate denial reasons.
enum Deny : uint32_t {
    kDenyNone     = 0u,
    kDenyBadStep  = 1u,
    kDenyLatched  = 2u,
    kDenyGate     = 3u,
    kDenyLevelArg = 4u,
    kDenyLevel    = 5u,
    kDenyNoE1b    = 6u,
    kDenyBusy     = 7u,
    kDenyAcquired = 8u,
    kDenyFrames   = 9u,
    kDenyBaseline = 10u,
};

// ---- Parameter builders & CAB encoding ----
constexpr uint32_t param_hardmin(uint32_t clk, uint32_t mhz) {
    return (clk << 16) | (mhz & 0xFFFFu);
}

constexpr bool valid_cab_ways(uint32_t ways) {
    return ways <= 16u;
}

constexpr uint32_t param_cab_for_uclk(uint32_t ways) {
    if (!valid_cab_ways(ways) || ways == 0u) return 0u;
    return (ways << 1) | 1u;
}

// ---- DFS DID -> kHz / VCO decoding ----
constexpr uint32_t did_divider(uint32_t did) {
    if (did < 0x08u) return 8u;
    if (did <= 0x3Fu) return did;
    if (did <= 0x5Fu) return 64u + (did - 0x40u) * 2u;
    if (did <= 0x7Eu) return 128u + (did - 0x60u) * 4u;
    return 512u;
}

constexpr uint32_t did_khz(uint32_t vcoKhz, uint32_t did) {
    const uint32_t div = did_divider(did);
    return static_cast<uint32_t>((static_cast<uint64_t>(vcoKhz) * 4ull) / div);
}

constexpr uint32_t vco_khz(uint32_t pllReq) {
    const uint32_t intPart  = pllReq & 0x1FFu;
    const uint32_t fracPart = pllReq >> 16;
    return intPart * 100000u +
           static_cast<uint32_t>((static_cast<uint64_t>(fracPart) * 100000ull) >> 16);
}

constexpr bool dfs_did_ok(uint32_t dfsVal) {
    return dfsVal >= 0x08u && dfsVal <= 0x7Fu;
}

struct Decoded {
    bool     ok        = false;
    bool     dentAgree = false;
    bool     chgDone   = false;
    uint32_t vcoKhz    = 0;
    uint32_t dispDid   = 0;
    uint32_t dppDid    = 0;
    uint32_t dispKhz   = 0;
    uint32_t dppKhz    = 0;
    uint32_t pllRaw    = 0;
    uint32_t dentRaw   = 0;
};

constexpr Decoded decode_clocks(uint32_t pllReq, uint32_t dfs0, uint32_t dfs1, uint32_t dentist) {
    Decoded d {};
    d.pllRaw  = pllReq;
    d.dentRaw = dentist;
    if (pllReq == 0xFFFFFFFFu || dfs0 == 0xFFFFFFFFu ||
        dfs1 == 0xFFFFFFFFu || dentist == 0xFFFFFFFFu) {
        return d;
    }
    const uint32_t vco = vco_khz(pllReq);
    if (vco == 0u || !dfs_did_ok(dfs0) || !dfs_did_ok(dfs1)) {
        return d;
    }
    const uint32_t wDisp = dentist & 0x7Fu;
    const uint32_t rDisp = (dentist >> 8) & 0x7Fu;
    const uint32_t wDpp  = (dentist >> 24) & 0x7Fu;
    d.ok        = true;
    d.vcoKhz    = vco;
    d.dispDid   = dfs0;
    d.dppDid    = dfs1;
    d.dispKhz   = did_khz(vco, dfs0);
    d.dppKhz    = did_khz(vco, dfs1);
    d.dentAgree = (wDisp == dfs0 && rDisp == dfs0 && wDpp == dfs1);
    d.chgDone   = ((dentist & kDentistChgDone) == kDentistChgDone);
    return d;
}

// ---- DPM level reply parsing ----
constexpr bool level_fine_grained(uint32_t rawCount) {
    return (rawCount & 0x80000000u) != 0u;
}

constexpr uint32_t level_count(uint32_t rawCount) {
    if (level_fine_grained(rawCount)) return 2u;
    return rawCount & 0xFFu;
}

constexpr uint32_t level_mhz(uint32_t rawVal) {
    return rawVal & 0xFFFFu;
}

constexpr uint32_t norm_mhz(uint32_t rawVal) {
    return (rawVal >= 20000u) ? (rawVal / 1000u) : rawVal;
}

// ---- Allowlist & pre-send validation ----
constexpr uint32_t resp_pre_check(uint32_t preResp) {
    if (preResp == 0u || preResp == 0xFFFFFFFFu) return kRefRespZero;
    return kAllow;
}

constexpr uint32_t allow_check(uint32_t level, uint32_t msg, uint32_t param,
                               uint32_t maxDispMhz, uint32_t maxDppMhz) {
    if (level < 1u || level > 4u) return kRefLevel;

    switch (msg) {
    case kMsgGetSmuVersion:
    case kMsgGetDriverIfVersion:
    case kMsgGetMsgHeaderVersion:
    case kMsgReturnHardMinStatus:
        return (param == 0u) ? kAllow : kRefParam;

    case kMsgGetDpmFreqByIndex: {
        const uint32_t clk = param >> 16;
        const uint32_t idx = param & 0xFFFFu;
        if (clk != kClkDispclk && clk != kClkDppclk) return kRefClk;
        if (idx < kDpmMaxLevels || idx == kIndexAll) return kAllow;
        return kRefParam;
    }

    case kMsgGetDcModeMaxDpmFreq: {
        const uint32_t clk = param >> 16;
        const uint32_t lo  = param & 0xFFFFu;
        if (clk != kClkDispclk && clk != kClkDppclk) return kRefClk;
        return (lo == 0u) ? kAllow : kRefParam;
    }

    case kMsgSetHardMinByFreq: {
        if (level < 2u) return kRefLevel;
        const uint32_t clk = param >> 16;
        const uint32_t mhz = param & 0xFFFFu;
        if (clk != kClkDispclk && clk != kClkDppclk) return kRefClk;
        if (mhz < 100u) return kRefLow;
        const uint32_t levelCap = (level <= 3u) ? 320u : 600u;
        if (mhz > levelCap) return kRefCap;
        const uint32_t recMax = (clk == kClkDispclk) ? maxDispMhz : maxDppMhz;
        if (recMax == 0u) return kRefNoMax;
        if (mhz > recMax) return kRefAboveMax;
        return kAllow;
    }

    default:
        return kRefMsg;
    }
}

// ---- Experiment plans, judgements, baseline & restore ----
struct RaiseReq {
    uint32_t clk = 0;
    uint32_t mhz = 0;
};

struct Plan {
    uint32_t nRaise     = 0;
    RaiseReq raise[2]   = {};
    uint32_t dwellMs    = 0;
    uint32_t dispKhzMin = 0;
    uint32_t dppKhzMin  = 0;
    bool     dispMoves  = false;
    bool     dppMoves   = false;
};

constexpr Plan plan_for(uint32_t step) {
    Plan p {};
    if (step == kE2) {
        p.nRaise = 1u;
        p.raise[0] = { kClkDispclk, 300u };
        p.dwellMs = 10000u;
        p.dispKhzMin = 300000u;
        p.dispMoves = true;
    } else if (step == kE3) {
        p.nRaise = 1u;
        p.raise[0] = { kClkDppclk, 300u };
        p.dwellMs = 10000u;
        p.dppKhzMin = 300000u;
        p.dppMoves = true;
    } else if (step == kE4) {
        p.nRaise = 2u;
        p.raise[0] = { kClkDispclk, kHoldMhz };
        p.raise[1] = { kClkDppclk, kHoldMhz };
        p.dwellMs = 60000u;
        p.dispKhzMin = 514000u;
        p.dppKhzMin = 500000u;
        p.dispMoves = true;
        p.dppMoves = true;
    }
    return p;
}

constexpr bool baseline_ok(const Decoded &d) {
    return d.ok && d.dentAgree && d.chgDone &&
           d.dispKhz >= 100000u && d.dispKhz <= 1600000u &&
           d.dppKhz >= 100000u && d.dppKhz <= 1600000u;
}

constexpr uint32_t restore_mhz_for(const Decoded &base, uint32_t clk) {
    if (!base.ok) return kRestoreMhz;
    const uint32_t khz = (clk == kClkDispclk) ? base.dispKhz : base.dppKhz;
    const uint32_t mhz = khz / 1000u;
    if (mhz < 100u || mhz > 1600u) return kRestoreMhz;
    return mhz;
}

constexpr bool restored_ok(const Decoded &base, const Decoded &cur) {
    return cur.ok && cur.dentAgree && cur.chgDone &&
           cur.dispKhz >= base.dispKhz && cur.dppKhz >= base.dppKhz;
}

constexpr bool at_start(const Decoded &base, const Decoded &cur) {
    return cur.ok && cur.dispDid == base.dispDid && cur.dppDid == base.dppDid;
}

constexpr uint32_t restore_mask(uint32_t raisedMask, const Decoded &base, const Decoded &cur) {
    uint32_t mask = raisedMask;
    if (cur.ok && base.ok) {
        if (cur.dispKhz < base.dispKhz) mask |= (1u << kClkDispclk);
        if (cur.dppKhz < base.dppKhz)   mask |= (1u << kClkDppclk);
    }
    return mask;
}

constexpr uint32_t judge_reading(const Plan &p, const Decoded &base, const Decoded &cur) {
    if (!cur.ok || !cur.dentAgree || !cur.chgDone) return kGlitch;
    if (cur.dispKhz < base.dispKhz || cur.dppKhz < base.dppKhz) return kRegressed;
    if (!p.dispMoves && cur.dispDid != base.dispDid) return kGlitch;
    if (!p.dppMoves  && cur.dppDid  != base.dppDid)  return kGlitch;
    if (p.dispMoves && cur.dispKhz < p.dispKhzMin) return kRefused;
    if (p.dppMoves  && cur.dppKhz  < p.dppKhzMin)  return kRefused;
    return kPass;
}

constexpr uint32_t judge_dwell(const Plan &p, const Decoded &base, const Decoded &cur) {
    if (!cur.ok || !cur.dentAgree || !cur.chgDone) return kGlitch;
    if (cur.dispKhz < base.dispKhz || cur.dppKhz < base.dppKhz) return kRegressed;
    if (p.dispMoves && cur.dispKhz < p.dispKhzMin) return kRegressed;
    if (p.dppMoves  && cur.dppKhz  < p.dppKhzMin)  return kRegressed;
    if (!p.dispMoves && cur.dispDid != base.dispDid) return kGlitch;
    if (!p.dppMoves  && cur.dppDid  != base.dppDid)  return kGlitch;
    return kPass;
}

constexpr uint32_t judge_e1b(uint32_t dispCount, uint32_t dispMaxMhz) {
    if (dispCount <= 1u || dispMaxMhz < 540u) return kShort;
    return kPass;
}

constexpr bool e1b_enables(uint32_t dispCount, uint32_t dispMaxMhz, uint32_t dppMaxMhz) {
    return dispCount >= 2u && dispMaxMhz > 0u && dppMaxMhz > 0u;
}

// ---- Sticky stop latch & pre-gate ----
struct Latch {
    bool     stopped      = false;
    uint32_t firstStep    = 0;
    uint32_t firstVerdict = 0;
};

constexpr bool is_stop_verdict(uint32_t v) {
    return v == kRefused || v == kTimeout || v == kRegressed || v == kGlitch;
}

constexpr Latch latch_apply(Latch l, uint32_t step, uint32_t verdict) {
    if (!l.stopped && is_stop_verdict(verdict)) {
        l.stopped      = true;
        l.firstStep    = step;
        l.firstVerdict = verdict;
    }
    return l;
}

constexpr uint32_t pre_gate(bool gateOk, uint32_t level, uint32_t step,
                            bool e1bDone, bool latched, bool busy) {
    if (step < kE1b || step > kE4) return kDenyBadStep;
    if (latched) return kDenyLatched;
    if (!gateOk) return kDenyGate;
    if (level < 1u || level > 4u) return kDenyLevelArg;
    if (step > level) return kDenyLevel;
    if (step >= kE2 && !e1bDone) return kDenyNoE1b;
    if (busy) return kDenyBusy;
    return kDenyNone;
}

// ---- Frame counter helpers (24-bit OTG frame counter) ----
constexpr uint32_t frame_delta(uint32_t before, uint32_t after) {
    return (after - before) & 0x00FFFFFFu;
}

constexpr bool frames_stalled(uint32_t lastFrame, uint32_t curFrame, uint32_t sinceAdvanceMs) {
    return frame_delta(lastFrame, curFrame) == 0u && sinceAdvanceMs >= 250u;
}

constexpr bool rate_ok(uint32_t refFrames, uint32_t refMs,
                       uint32_t dwellFrames, uint32_t dwellMs) {
    if (refFrames == 0u || refMs == 0u || dwellMs == 0u) return false;
    const uint64_t lhs = static_cast<uint64_t>(dwellFrames) * refMs;
    const uint64_t rhs = static_cast<uint64_t>(refFrames) * dwellMs;
    const uint64_t diff = (lhs >= rhs) ? (lhs - rhs) : (rhs - lhs);
    return diff * 100ull <= rhs * 2ull;
}

// ---- DAL Clock Snapshot types (consumed by DML 2.1 SoC & DCN property export) ----
struct ClockSnapshotRow {
    uint32_t rawCount = 0;
    uint32_t count    = 0;
    uint32_t kHz[kDpmMaxLevels] = {};
    uint32_t rawDcMax = 0;
    uint32_t dcMaxKHz = 0;
    bool     fineGrained = false;
};

struct ClockSnapshotReferences {
    uint32_t pllRequest = 0;
    uint32_t dpRefDfs   = 0;
    uint32_t dchubTimer = 0;
};

struct ClockSnapshot {
    ClockSnapshotRow dcfclk {};
    ClockSnapshotRow socclk {};
    ClockSnapshotRow dtbclk {};
    ClockSnapshotRow dispclk {};
    ClockSnapshotRow dppclk {};
    ClockSnapshotRow uclk {};
    ClockSnapshotRow fclk {};
    uint32_t umcChannels = 0;
    ClockSnapshotReferences references {};
};

struct SnapshotClock {
    uint32_t id;
    const char *name;
    ClockSnapshotRow ClockSnapshot::*row;
};

constexpr SnapshotClock kSnapshotClocks[7] = {
    { kClkDcfclk,  "DCFCLK",  &ClockSnapshot::dcfclk  },
    { kClkSocclk,  "SOCCLK",  &ClockSnapshot::socclk  },
    { kClkDtbclk,  "DTBCLK",  &ClockSnapshot::dtbclk  },
    { kClkDispclk, "DISPCLK", &ClockSnapshot::dispclk },
    { kClkDppclk,  "DPPCLK",  &ClockSnapshot::dppclk  },
    { kClkUclk,    "UCLK",    &ClockSnapshot::uclk    },
    { kClkFclk,    "FCLK",    &ClockSnapshot::fclk    },
};

// ---- Clock Hold state machine (row-120 mode trial support) ----
enum HoldSt : uint32_t {
    kHsIdle      = 0u,
    kHsRaising   = 1u,
    kHsHeld      = 2u,
    kHsReleasing = 3u,
    kHsReleased  = 4u,
    kHsStuck     = 5u,
    kHsInvalid   = 0xFFu,
};

inline const char *hold_state_name(uint32_t st) {
    switch (st) {
    case kHsIdle:      return "IDLE";
    case kHsRaising:   return "RAISING";
    case kHsHeld:      return "HELD";
    case kHsReleasing: return "RELEASING";
    case kHsReleased:  return "RELEASED";
    case kHsStuck:     return "STUCK";
    default:           return "INVALID";
    }
}

enum HoldEv : uint32_t {
    kEvRaise       = 0u,
    kEvHeld        = 1u,
    kEvNothingSent = 2u,
    kEvUnwound     = 3u,
    kEvRaiseStuck  = 4u,
    kEvRelease     = 5u,
    kEvReleased    = 6u,
    kEvStuck       = 7u,
};

constexpr uint32_t hold_next(uint32_t st, uint32_t ev) {
    if (st == kHsIdle     && ev == kEvRaise)       return kHsRaising;
    if (st == kHsReleased && ev == kEvRaise)       return kHsRaising;
    if (st == kHsRaising  && ev == kEvHeld)        return kHsHeld;
    if (st == kHsRaising  && ev == kEvNothingSent) return kHsIdle;
    if (st == kHsRaising  && ev == kEvUnwound)     return kHsReleased;
    if (st == kHsRaising  && ev == kEvRaiseStuck)  return kHsStuck;
    if (st == kHsHeld     && ev == kEvRelease)     return kHsReleasing;
    if (st == kHsReleasing && ev == kEvReleased)   return kHsReleased;
    if (st == kHsHeld     && ev == kEvStuck)       return kHsStuck;
    if (st == kHsReleasing && ev == kEvStuck)      return kHsStuck;
    return kHsInvalid;
}

enum Owner : uint32_t {
    kOwnerIdle = 0u,
    kOwnerDal  = 1u,
    kOwnerHold = 2u,
};

enum HoldPre : uint32_t {
    kHpOk      = 0u,
    kHpLevel   = 1u,
    kHpNoE1b   = 2u,
    kHpLatched = 3u,
    kHpState   = 4u,
    kHpOwner   = 5u,
};

constexpr uint32_t hold_pre_check(uint32_t level, bool e1bDone, bool stopped,
                                  uint32_t state, uint32_t owner) {
    if (level != 4u) return kHpLevel;
    if (!e1bDone) return kHpNoE1b;
    if (stopped) return kHpLatched;
    if (state != kHsIdle && state != kHsReleased) return kHpState;
    if (owner != kOwnerIdle) return kHpOwner;
    return kHpOk;
}

constexpr bool hold_clocks_ok(const Decoded &d, uint32_t needDispKhz, uint32_t needDppKhz) {
    return d.ok && d.dentAgree && d.chgDone &&
           d.dispKhz >= needDispKhz && d.dppKhz >= needDppKhz;
}

enum HoldHmRc : uint32_t {
    kHmOk          = 0u,
    kHmFailed      = 1u,
    kHmPollTimeout = 2u,
    kHmMailbox     = 3u,
};

enum HoldRc : uint32_t {
    kHrOk       = 0u,
    kHrNoIo     = 1u,
    kHrPre      = 2u,
    kHrBaseline = 3u,
    kHrMsg      = 4u,
    kHrPoll     = 5u,
    kHrMailbox  = 6u,
    kHrClocks   = 7u,
};

enum RelRc : uint32_t {
    kRlOk         = 0u,
    kRlNotHeld    = 1u,
    kRlBadRestore = 2u,
    kRlMsg        = 3u,
    kRlMailbox    = 4u,
    kRlNotBack    = 5u,
};

enum HoldFlags : uint32_t {
    kHfRaised      = 1u << 0,
    kHfReleased    = 1u << 1,
    kHfStuck       = 1u << 2,
    kHfMailboxLost = 1u << 3,
};

struct HoldRep {
    uint32_t state          = kHsIdle;
    uint32_t pre            = kHpOk;
    uint32_t rc             = kHrOk;
    uint32_t relRc          = kRlOk;
    uint32_t flags          = 0;
    uint32_t nMsg           = 0;
    uint32_t raiseMs        = 0;
    uint32_t relMs          = 0;
    uint32_t khzRaised[2]   = {};
    uint32_t khzReleased[2] = {};
};

struct HoldCtl {
    volatile uint32_t  state = kHsIdle;
    volatile uint32_t *owner = nullptr;
    Decoded            base {};
    uint32_t           needDispKhz = 0;
    uint32_t           needDppKhz  = 0;
};

struct HoldIo {
    void     *ctx = nullptr;
    uint32_t (*hard_min)(void *ctx, uint32_t clk, uint32_t mhz, bool *acked) = nullptr;
    bool     (*decode)(void *ctx, Decoded *out) = nullptr;
    void     (*sleep_ms)(void *ctx, uint32_t ms) = nullptr;
    uint64_t (*now_us)(void *ctx) = nullptr;
    void     (*latch_stop)(void *ctx) = nullptr;
    void     (*log_event)(void *ctx, uint32_t code, uint32_t a, uint32_t b, uint32_t c) = nullptr;
};

inline uint32_t hold_state_now(const HoldCtl &c) {
    return __atomic_load_n(&c.state, __ATOMIC_ACQUIRE);
}

inline bool hold_cas_state(HoldCtl &c, uint32_t ev) {
    while (true) {
        uint32_t cur = __atomic_load_n(&c.state, __ATOMIC_ACQUIRE);
        const uint32_t nxt = hold_next(cur, ev);
        if (nxt == kHsInvalid) return false;
        if (__atomic_compare_exchange_n(&c.state, &cur, nxt, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
}

namespace detail {

inline bool wait_clocks_settled(const HoldIo &io, uint32_t maxMs,
                                bool (*pred)(const Decoded &, uint32_t, uint32_t),
                                uint32_t a, uint32_t b, Decoded *last) {
    const uint64_t t0 = io.now_us(io.ctx);
    while (true) {
        Decoded d {};
        if (io.decode(io.ctx, &d)) {
            if (last) *last = d;
            if (pred(d, a, b)) return true;
        }
        const uint64_t elapsedMs = (io.now_us(io.ctx) - t0) / 1000ull;
        if (elapsedMs >= maxMs) return false;
        io.sleep_ms(io.ctx, 10u);
    }
}

inline bool pred_hold_met(const Decoded &d, uint32_t needDisp, uint32_t needDpp) {
    return hold_clocks_ok(d, needDisp, needDpp);
}

inline bool pred_released_below(const Decoded &d, uint32_t needDisp, uint32_t needDpp) {
    return d.ok && d.dentAgree && d.chgDone &&
           d.dispKhz < needDisp && d.dppKhz < needDpp;
}

} // namespace detail

inline uint32_t hold_raise(const HoldIo &io, HoldCtl &c, HoldRep &rep,
                           uint32_t level, bool e1bDone, bool stopped,
                           uint32_t needDispKhz, uint32_t needDppKhz,
                           Decoded *outAfter) {
    rep = HoldRep {};
    if (!io.hard_min || !io.decode || !io.sleep_ms || !io.now_us || !io.latch_stop || !c.owner) {
        rep.rc = kHrNoIo;
        rep.state = hold_state_now(c);
        return kHrNoIo;
    }

    const uint32_t curOwner = __atomic_load_n(c.owner, __ATOMIC_ACQUIRE);
    const uint32_t pre = hold_pre_check(level, e1bDone, stopped, hold_state_now(c), curOwner);
    rep.pre = pre;
    if (pre != kHpOk) {
        rep.rc = kHrPre;
        rep.state = hold_state_now(c);
        return kHrPre;
    }

    uint32_t expectedOwner = kOwnerIdle;
    if (!__atomic_compare_exchange_n(c.owner, &expectedOwner, kOwnerHold, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        rep.pre = kHpOwner;
        rep.rc = kHrPre;
        rep.state = hold_state_now(c);
        return kHrPre;
    }

    if (!hold_cas_state(c, kEvRaise)) {
        __atomic_store_n(c.owner, kOwnerIdle, __ATOMIC_RELEASE);
        rep.pre = kHpState;
        rep.rc = kHrPre;
        rep.state = hold_state_now(c);
        return kHrPre;
    }

    const uint64_t tStart = io.now_us(io.ctx);
    Decoded base {};
    if (!io.decode(io.ctx, &base) || !baseline_ok(base) ||
        hold_clocks_ok(base, needDispKhz, needDppKhz)) {
        hold_cas_state(c, kEvNothingSent);
        __atomic_store_n(c.owner, kOwnerIdle, __ATOMIC_RELEASE);
        rep.rc = kHrBaseline;
        rep.state = hold_state_now(c);
        return kHrBaseline;
    }

    c.base = base;
    c.needDispKhz = needDispKhz;
    c.needDppKhz  = needDppKhz;

    const uint32_t clks[2] = { kClkDispclk, kClkDppclk };
    bool acked[2] = { false, false };
    uint32_t failRc = kHrOk;
    bool mailboxLost = false;

    for (int i = 0; i < 2; ++i) {
        bool ack = false;
        const uint32_t r = io.hard_min(io.ctx, clks[i], kHoldMhz, &ack);
        rep.nMsg++;
        if (ack) acked[i] = true;
        if (r != kHmOk) {
            if (r == kHmMailbox) {
                failRc = kHrMailbox;
                mailboxLost = true;
            } else if (r == kHmPollTimeout) {
                failRc = kHrPoll;
            } else {
                failRc = kHrMsg;
            }
            break;
        }
    }

    auto unwind_and_finish = [&](uint32_t errRc) -> uint32_t {
        if (mailboxLost) {
            rep.flags |= kHfMailboxLost | kHfStuck;
            hold_cas_state(c, kEvRaiseStuck);
            io.latch_stop(io.ctx);
            rep.rc = errRc;
            rep.state = hold_state_now(c);
            rep.raiseMs = static_cast<uint32_t>((io.now_us(io.ctx) - tStart) / 1000ull);
            return errRc;
        }

        if (!acked[0] && !acked[1]) {
            hold_cas_state(c, kEvNothingSent);
            __atomic_store_n(c.owner, kOwnerIdle, __ATOMIC_RELEASE);
            rep.rc = errRc;
            rep.state = hold_state_now(c);
            rep.raiseMs = static_cast<uint32_t>((io.now_us(io.ctx) - tStart) / 1000ull);
            return errRc;
        }

        bool unwindOk = true;
        for (int i = 1; i >= 0; --i) {
            if (!acked[i]) continue;
            bool uAck = false;
            const uint32_t ur = io.hard_min(io.ctx, clks[i], restore_mhz_for(base, clks[i]), &uAck);
            rep.nMsg++;
            if (ur == kHmMailbox) {
                rep.flags |= kHfMailboxLost;
                unwindOk = false;
                break;
            }
            if (ur == kHmFailed) {
                unwindOk = false;
                break;
            }
        }

        Decoded afterRel {};
        if (unwindOk) {
            const bool back = detail::wait_clocks_settled(
                io, kHoldReleaseVerifyMs, detail::pred_released_below,
                needDispKhz, needDppKhz, &afterRel);
            if (!back || !restored_ok(base, afterRel)) unwindOk = false;
        }

        if (!unwindOk) {
            rep.flags |= kHfStuck;
            hold_cas_state(c, kEvRaiseStuck);
            io.latch_stop(io.ctx);
        } else {
            hold_cas_state(c, kEvUnwound);
            __atomic_store_n(c.owner, kOwnerIdle, __ATOMIC_RELEASE);
        }
        rep.rc = errRc;
        rep.state = hold_state_now(c);
        rep.raiseMs = static_cast<uint32_t>((io.now_us(io.ctx) - tStart) / 1000ull);
        return errRc;
    };

    if (failRc != kHrOk) {
        return unwind_and_finish(failRc);
    }

    Decoded after {};
    const bool met = detail::wait_clocks_settled(
        io, kHoldSettleMs, detail::pred_hold_met, needDispKhz, needDppKhz, &after);
    if (!met) {
        return unwind_and_finish(kHrClocks);
    }

    hold_cas_state(c, kEvHeld);
    rep.flags |= kHfRaised;
    rep.rc = kHrOk;
    rep.state = hold_state_now(c);
    rep.raiseMs = static_cast<uint32_t>((io.now_us(io.ctx) - tStart) / 1000ull);
    rep.khzRaised[0] = after.dispKhz;
    rep.khzRaised[1] = after.dppKhz;
    if (outAfter) *outAfter = after;
    if (io.log_event) io.log_event(io.ctx, 1u, after.dispKhz, after.dppKhz, rep.raiseMs);
    return kHrOk;
}

inline uint32_t hold_release(const HoldIo &io, HoldCtl &c, HoldRep &rep, bool restoreBad) {
    rep.relRc = kRlOk;
    if (!io.hard_min || !io.decode || !io.sleep_ms || !io.now_us || !io.latch_stop || !c.owner) {
        rep.relRc = kRlNotHeld;
        rep.state = hold_state_now(c);
        return kRlNotHeld;
    }

    if (restoreBad) {
        if (!hold_cas_state(c, kEvStuck)) {
            rep.relRc = kRlNotHeld;
            rep.state = hold_state_now(c);
            return kRlNotHeld;
        }
        rep.flags |= kHfStuck;
        rep.relRc = kRlBadRestore;
        rep.state = hold_state_now(c);
        io.latch_stop(io.ctx);
        if (io.log_event) io.log_event(io.ctx, 3u, kRlBadRestore, 0u, 0u);
        return kRlBadRestore;
    }

    if (!hold_cas_state(c, kEvRelease)) {
        rep.relRc = kRlNotHeld;
        rep.state = hold_state_now(c);
        return kRlNotHeld;
    }

    const uint64_t tStart = io.now_us(io.ctx);
    const uint32_t clks[2] = { kClkDppclk, kClkDispclk };
    uint32_t errRc = kRlOk;

    for (int i = 0; i < 2; ++i) {
        bool ack = false;
        const uint32_t r = io.hard_min(io.ctx, clks[i], restore_mhz_for(c.base, clks[i]), &ack);
        rep.nMsg++;
        if (r == kHmMailbox) {
            rep.flags |= kHfMailboxLost;
            errRc = kRlMailbox;
            break;
        }
        if (r == kHmFailed) {
            errRc = kRlMsg;
            break;
        }
        // kHmPollTimeout still permits verification via DFS readback.
    }

    Decoded after {};
    if (errRc == kRlOk) {
        const bool dropped = detail::wait_clocks_settled(
            io, kHoldReleaseVerifyMs, detail::pred_released_below,
            c.needDispKhz, c.needDppKhz, &after);
        rep.khzReleased[0] = after.dispKhz;
        rep.khzReleased[1] = after.dppKhz;
        if (!dropped || !restored_ok(c.base, after)) {
            errRc = kRlNotBack;
        }
    }

    rep.relMs = static_cast<uint32_t>((io.now_us(io.ctx) - tStart) / 1000ull);
    if (errRc != kRlOk) {
        hold_cas_state(c, kEvStuck);
        rep.flags |= kHfStuck;
        rep.relRc = errRc;
        rep.state = hold_state_now(c);
        io.latch_stop(io.ctx);
        if (io.log_event) io.log_event(io.ctx, 3u, errRc, after.dispKhz, after.dppKhz);
        return errRc;
    }

    hold_cas_state(c, kEvReleased);
    __atomic_store_n(c.owner, kOwnerIdle, __ATOMIC_RELEASE);
    rep.flags |= kHfReleased;
    rep.relRc = kRlOk;
    rep.state = hold_state_now(c);
    if (io.log_event) io.log_event(io.ctx, 2u, after.dispKhz, after.dppKhz, rep.relMs);
    return kRlOk;
}

} // namespace rdna4dal
