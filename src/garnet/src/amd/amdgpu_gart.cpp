// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions ported from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_gart.cpp,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)
// Uses batched write-combining PTE stores (WBAR0_64_WC) followed by a single
// storeFence() and HDP/TLB invalidation.

#include "amdgpu_gart.h"
#include "amdgpu_gmc.h"
#include "amdgpu_log.h"

#define GART_LOG(fmt, ...) AMDGPU_LOG("gart", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

constexpr uint64_t kGpuPageBytes = 4096ull;

} // namespace

kern_return_t gart_init(DeviceContext &dev, GMCContext &gmc, GARTContext &gart) {
    gart = GARTContext {};
    if (!gmc.inited || gmc.gart_size == 0ull || (gmc.gart_size & 4095ull) != 0ull ||
        (gmc.gart_start & 4095ull) != 0ull || gmc.gart_pt_bus < gmc.vram_start) {
        return kIOReturnNotReady;
    }

    const uint64_t ptVramOff = gmc.gart_pt_bus - gmc.vram_start;
    const uint64_t pages = gmc.gart_size / kGpuPageBytes;
    if (pages > UINT32_MAX || pages > gmc.gart_pt_size / 8ull) {
        return kIOReturnNotReady;
    }
    const uint64_t barBound = bar0_cpu_bound(dev);
    if (ptVramOff > barBound || gmc.gart_pt_size > barBound - ptVramOff) {
        return kIOReturnNotReady;
    }

    gart.enabled = true;
    gart.pageTableVRAMOffset = ptVramOff;
    gart.pageTableSize = gmc.gart_pt_size;
    gart.numPTEs = static_cast<uint32_t>(pages);
    gart.gartStart = gmc.gart_start;
    gart.gartEnd = gmc.gart_start + gmc.gart_size - 1ull;
    gart.gartSize = gmc.gart_size;
    gart.nextOffset = gmc.gart_bump_offset;
    gart.gmc = &gmc;
    gart.reads_supported = true;

    GART_LOG("ready: [%#llx..%#llx) %u PTEs pt_off=%#llx",
             static_cast<unsigned long long>(gart.gartStart),
             static_cast<unsigned long long>(gart.gartEnd + 1ull),
             gart.numPTEs,
             static_cast<unsigned long long>(gart.pageTableVRAMOffset));
    return kIOReturnSuccess;
}

} // namespace amdgpu
