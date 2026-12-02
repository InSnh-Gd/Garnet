// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_compute_test.h, amdgpu_compute_packets.h) and adapted for
// Garnet IOKit kernel execution across GFX 12.0.x (Navi 44 + Navi 48).

#pragma once

#include <stdint.h>

#include "amdgpu_cp.h"
#include "amdgpu_gmc.h"
#include "amdgpu_regs.h"

namespace amdgpu {

constexpr uint32_t kComputeThreadsX = 32u;
constexpr uint32_t kComputeMagic    = 0xCA11ED47u;
constexpr uint32_t kComputeHsaMagic = 0xCA6AED47u;

struct ComputeTestResult {
    bool     ib_test_passed   = false;
    bool     fence_landed     = false;
    uint32_t fence_expected   = 0;
    uint32_t lanes_checked    = 0;
    uint32_t lanes_mismatched = 0;
    uint64_t elapsed_us       = 0;
    uint32_t observed[kComputeThreadsX] = {};
};

// Embedded GFX12 Wave32 store-magic shader (writes kComputeMagic + lane_id to s[0:1] + lane_id * 4).
const uint8_t *compute_store_magic_code(uint32_t *outBytes);

// Build a GFX12 PM4 compute dispatch IB targeting codeVa and resultVa.
// Returns the number of dwords written, or 0 if capacity/alignment is insufficient.
uint32_t compute_build_va_dispatch_ib(const DeviceContext &dev, uint32_t *out,
                                      uint32_t capacity, uint64_t codeVa,
                                      uint64_t resultVa);

// End-to-end kernel compute dispatch self-test through the GFX/CP ring.
kern_return_t compute_dispatch_test(DeviceContext &dev, GMCContext &gmc,
                                    CPContext &cp, ComputeTestResult *out,
                                    bool hsaAbi = false);

} // namespace amdgpu
