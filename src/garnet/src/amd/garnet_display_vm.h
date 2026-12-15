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

// Default-ON GFX12 Inline DCC scanout gate (disabled if garnet-dcc-scanout=0,
// garnet-tiled-scanout=0, or garnet-dcc=0 is set on boot-args).
bool display_vm_dcc_scanout_enabled();

// Live 4-level MMHUB VMID 15 page-table lifecycle for DCN HUBP Inline DCC scanout.
// Maps ONLY active VRAM pages (hard fail-closed reject on SysMem/OOB), read-only
// with PTE.DCC (bit 58), RETRY_PERMISSION_OR_INVALID_PAGE_FAULT=0, and invalidates
// MMHUB VMID 15 TLB under gMmhubInvalidateLock before returning outGpuVa.
bool display_vm_map_vram_bo(uint64_t boToken, uint64_t vramMc, uint64_t sizeBytes,
                            bool enableDcc, uint64_t *outGpuVa);

// Decrements the VMID 15 mapping reference for boToken. Only unmaps and recycles
// the VA slot once PipeFlipTable EARLIEST_INUSE retirement releases the final hold;
// when leak=true (GPU hung or unconfirmed revert), quarantines the slot without freeing PT VRAM.
void display_vm_unmap_vram_bo(uint64_t boToken, bool leak);

// Tears down all active VMID 15 display mappings and disables MMVM_CONTEXT15_CNTL.
// Must be called strictly AFTER all HUBPs have reverted to VMID 0 (S3 suspend / shutdown).
void display_vm_teardown(bool leak);

} // namespace amdgpu
