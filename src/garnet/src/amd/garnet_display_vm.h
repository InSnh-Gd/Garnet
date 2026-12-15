// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_display_vm.h: Dedicated MMHUB VMID 15 diagnostic probe and display
// GPUVM management declarations for RDNA 4 DCN HUBP.

#pragma once

#include <IOKit/IOReturn.h>
#include <stdint.h>

#include "amdgpu_init.h"

namespace amdgpu {

struct DisplayVmProbeResult {
    bool          ran              = false;
    bool          passed           = false;
    kern_return_t status           = kIOReturnSuccess;
    uint32_t      mmhubFaultStatus = 0u;
    uint32_t      hubpUnderflow    = 0u;
    uint64_t      probedVa         = 0ull;
    uint64_t      probedMc         = 0ull;
    uint64_t      ptBytes          = 0ull;
    const char   *reason           = "skipped";
};

// Opt-in diagnostic probe (garnet-vmid15-probe=1): builds a read-only 4-level
// MMHUB VMID 15 page table over the active linear primary framebuffer, flushes
// MMHUB VMID 15 TLB under gMmhubInvalidateLock, verifies 1-frame HUBP VMID 15
// latch with 0 MMHUB faults and 0 HUBP underflow, then atomically restores
// VMID 0 physical scanout and frees the temporary page tables.
DisplayVmProbeResult run_mmhub_vmid15_probe(BringupContext &ctx);

} // namespace amdgpu
