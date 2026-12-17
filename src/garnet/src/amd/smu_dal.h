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
