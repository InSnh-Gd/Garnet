// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_s1b.h: Boot-time GFX12 4-level VM self-test (VMID 8) interface
// and native-boot legacy refusal latch.

#pragma once

#include <stdint.h>

#include "garnet_native_boot_pure.h"

namespace amdgpu {

struct BringupContext;

struct NativeS1bState {
    uint32_t gate         { rdna4native::kGateOff };
    bool     ran          { false };
    bool     positivePass { false };
    bool     faultPass    { false };
    bool     stopped      { false };
    uint32_t failLeg      { 0u };
    uint32_t faultVmid    { 0u };
    uint32_t faultStatus  { 0u };
    uint64_t faultAddr    { 0ull };
    uint64_t rootPa       { 0ull };
    uint64_t testMc       { 0ull };
};

// Latch garnet-native boot-arg and run the 5-leg VMID 8 self-test on boot.
void native_s1b_run(BringupContext &ctx);

// Read-only state snapshot of the S1b boot self-test.
const NativeS1bState &native_s1b_state();

// True once native-boot mode is latched ON.
bool native_s1b_latched();

// Refuses legacy diagnostic GPU mutation sites on native boots.
bool native_s1b_refuse(uint32_t site);

// Tear down / release any boot-time self-test scratch resources on stop().
void native_s1b_shutdown(BringupContext &ctx);

} // namespace amdgpu
