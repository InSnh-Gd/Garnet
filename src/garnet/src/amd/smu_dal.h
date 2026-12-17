// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Public SMU DALSMC mailbox interface for DCN 4.01 display clock queries,
// guarded DISPCLK/DPPCLK experiment steps, clock holds, and FAMS2/SubVP CAB.

#pragma once

#include <stdint.h>

#include "amdgpu_regs.h"
#include "smu_dal_pure.h"

struct rdna4n_dal_result;

namespace rdna4dal {

// Default-ON kill-switch for post-modeset / post-unplug DISPCLK/DPPCLK lowering
// (garnet-dispclk-lower=0 disables lowering; absent or non-zero keeps it enabled).
constexpr bool dispclk_lower_boot_enabled(bool present, uint32_t value) {
    return !present || value != 0u;
}

// Raise-skip compares strictly against our last SMU-requested hard-min, never live DFS.
// Live DFS can sit transiently above a lowered hard-min; skipping on live DFS risks
// PMFW later dropping clocks below need and causing HUBP/OPTC underflow.
constexpr bool raise_skip_allowed(uint32_t reqDispKhz, uint32_t reqDppKhz,
                                  uint32_t needDispKhz, uint32_t needDppKhz) {
    return reqDispKhz > 0u && reqDppKhz > 0u &&
           reqDispKhz >= needDispKhz && reqDppKhz >= needDppKhz;
}

constexpr void pipe_clock_floors_for_mode(uint32_t pclkKhz, bool odmCombined,
                                          uint32_t *dispKhzOut, uint32_t *dppKhzOut) {
    const uint32_t pipePclk = odmCombined ? ((pclkKhz + 1u) / 2u) : pclkKhz;
    if (dispKhzOut) {
        *dispKhzOut = static_cast<uint32_t>((static_cast<uint64_t>(pipePclk) * 105ull + 99ull) / 100ull);
    }
    if (dppKhzOut) {
        *dppKhzOut = static_cast<uint32_t>((static_cast<uint64_t>(pipePclk) * 103ull + 99ull) / 100ull);
    }
}

struct LowerPlan {
    bool     lowerDisp     = false;
    bool     lowerDpp      = false;
    uint32_t targetDispMhz = 0u;
    uint32_t targetDppMhz  = 0u;
};

// Compute whether SMU-requested hard-min DISPCLK/DPPCLK can safely lower to the max of
// all active pipe floors (including ODM partners and FAMS2 phantom pipes) and the
// boot/VBIOS floor. Skipping pre-lower per-pipe DPP DTO reprogramming is valid because
// Garnet enforces unity DPP DTOs (kDppClkDtoUnit = 0x00ff00ff) across all DCN pipes.
constexpr LowerPlan plan_display_clock_lower(uint32_t reqDispKhz, uint32_t reqDppKhz,
                                             const uint32_t pipeDispKhz[4],
                                             const uint32_t pipeDppKhz[4],
                                             uint32_t bootDispKhz, uint32_t bootDppKhz,
                                             uint32_t minDispMhz, uint32_t minDppMhz) {
    LowerPlan p {};
    uint32_t needDispKhz = bootDispKhz;
    uint32_t needDppKhz  = bootDppKhz;
    if (pipeDispKhz && pipeDppKhz) {
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (pipeDispKhz[i] > needDispKhz) needDispKhz = pipeDispKhz[i];
            if (pipeDppKhz[i] > needDppKhz)   needDppKhz  = pipeDppKhz[i];
        }
    }
    const uint32_t minDispKhz = (minDispMhz >= 100u) ? (minDispMhz * 1000u) : 100000u;
    const uint32_t minDppKhz  = (minDppMhz >= 100u)  ? (minDppMhz * 1000u)  : 100000u;
    if (needDispKhz < minDispKhz) needDispKhz = minDispKhz;
    if (needDppKhz < minDppKhz)   needDppKhz  = minDppKhz;
    if (bootDispKhz == 0u && minDispMhz == 0u && needDispKhz < kRestoreMhz * 1000u) {
        needDispKhz = kRestoreMhz * 1000u;
    }
    if (bootDppKhz == 0u && minDppMhz == 0u && needDppKhz < kRestoreMhz * 1000u) {
        needDppKhz = kRestoreMhz * 1000u;
    }
    const uint32_t needDispMhz = (needDispKhz + 999u) / 1000u;
    const uint32_t needDppMhz  = (needDppKhz + 999u) / 1000u;
    const uint32_t reqDispMhz  = reqDispKhz / 1000u;
    const uint32_t reqDppMhz   = reqDppKhz / 1000u;
    p.targetDispMhz = needDispMhz;
    p.targetDppMhz  = needDppMhz;
    p.lowerDisp     = (reqDispMhz > 0u) && (needDispMhz < reqDispMhz);
    p.lowerDpp      = (reqDppMhz > 0u) && (needDppMhz < reqDppMhz);
    return p;
}

} // namespace rdna4dal

namespace amdgpu {

struct DalMsg {
    uint32_t msg     = 0;
    uint32_t param   = 0;
    uint32_t preResp = 0;
    uint32_t resp    = 0;
    uint32_t arg     = 0;
    uint32_t us      = 0;
    uint32_t refuse  = 0;
};

uint32_t      dal_gated_level();
bool          dal_busy();
bool          smu_dal_clocks_enabled();
bool          smu_dal_dispclk_lower_enabled();
bool          smu_dal_requested_display_clocks(uint32_t *dispKhzOut, uint32_t *dppKhzOut);
bool          smu_dal_requested_clocks_satisfy(uint32_t dispClkKhz, uint32_t dppClkKhz);
kern_return_t smu_dal_query_clock_max_khz(const DeviceContext &dev, uint32_t clkId,
                                          uint32_t *maxKhzOut);
kern_return_t smu_dal_set_display_clocks(const DeviceContext &dev,
                                         uint32_t dispClkKhz, uint32_t dppClkKhz,
                                         uint32_t maxDispKhz = 0u, uint32_t maxDppKhz = 0u,
                                         rdna4dal::Decoded *afterOut = nullptr);
kern_return_t smu_dal_set_pipe_display_clocks(const DeviceContext &dev,
                                              uint32_t otgIdx,
                                              uint32_t dispClkKhz, uint32_t dppClkKhz,
                                              uint32_t maxDispKhz = 0u, uint32_t maxDppKhz = 0u,
                                              rdna4dal::Decoded *afterOut = nullptr);
kern_return_t smu_dal_lower_display_clocks_to_floors(const DeviceContext &dev,
                                                     uint32_t maxDispKhz = 0u,
                                                     uint32_t maxDppKhz = 0u,
                                                     rdna4dal::Decoded *afterOut = nullptr);
void          smu_dal_record_pipe_display_clocks(uint32_t otgIdx,
                                                 uint32_t dispClkKhz, uint32_t dppClkKhz);
void          smu_dal_clear_pipe_display_clocks(uint32_t otgIdx);
void          smu_dal_reset_pipe_display_clocks();
kern_return_t smu_dal_send(const DeviceContext &dev, uint32_t msg, uint32_t param, DalMsg *out);
kern_return_t dal_run_step(const DeviceContext &dev, uint32_t step, rdna4n_dal_result *out);

uint32_t      dal_hold_pre();
uint32_t      dal_hold_state();
uint32_t      dal_hold_raise(const DeviceContext &dev, uint32_t needDispKhz, uint32_t needDppKhz,
                             rdna4dal::HoldRep *rep, rdna4dal::Decoded *after);
uint32_t      dal_hold_release(const DeviceContext &dev, bool restoreBad, rdna4dal::HoldRep *rep);

kern_return_t smu_dal_query_clock_snapshot(const DeviceContext &dev,
                                           uint32_t dchubTimerReg,
                                           rdna4dal::ClockSnapshot &out);

kern_return_t smu_dal_arm_fams2_subvp(const DeviceContext &dev, uint32_t cabWays);
kern_return_t smu_dal_disarm_fams2_subvp(const DeviceContext &dev, bool hadCab);
kern_return_t smu_dal_set_uclk_pstate_allow(const DeviceContext &dev, bool allow);
kern_return_t smu_dal_set_dcfclk_floor(const DeviceContext &dev, uint32_t mhz,
                                       uint32_t *respOut = nullptr,
                                       uint32_t *appliedMhzOut = nullptr);

} // namespace amdgpu
