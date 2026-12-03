// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GFX12 PM4 Type-3 packet constants derived from AMD's MIT-licensed Linux
// kernel GFX12 headers (drivers/gpu/drm/amd/amdgpu/soc24.h and nvd.h;
// Copyright Advanced Micro Devices, Inc.).

#pragma once

#include <stdint.h>

namespace amdgpu {

constexpr uint32_t kP3_NOP                = 0x10u;
constexpr uint32_t kP3_DISPATCH_DIRECT    = 0x15u;
constexpr uint32_t kP3_CONTEXT_CONTROL    = 0x28u;
constexpr uint32_t kP3_WRITE_DATA         = 0x37u;
constexpr uint32_t kP3_WAIT_REG_MEM       = 0x3Cu;
constexpr uint32_t kP3_INDIRECT_BUFFER    = 0x3Fu;
constexpr uint32_t kP3_EVENT_WRITE        = 0x46u;
constexpr uint32_t kP3_RELEASE_MEM        = 0x49u;
constexpr uint32_t kP3_ACQUIRE_MEM        = 0x58u;
constexpr uint32_t kP3_WAIT_REG_MEM64     = 0x5Cu;
constexpr uint32_t kP3_SET_SH_REG         = 0x76u;
constexpr uint32_t kP3_SET_UCONFIG_REG       = 0x79u;
constexpr uint32_t kP3_SET_UCONFIG_REG_START = 0xC000u;

constexpr uint32_t kP3_INDIRECT_BUFFER_VALID = (1u << 23);

constexpr uint32_t kGfx12ShRegBase        = 0x2C00u;
constexpr uint32_t kGfx12UconfigRegBase   = 0xC000u;

constexpr uint32_t cp_p3(uint32_t opcode, uint32_t countMinus1) {
    return (3u << 30) | ((countMinus1 & 0x3FFFu) << 16) | ((opcode & 0xFFu) << 8);
}

// Single-dword GFX12 Type-3 NOP (count = 0x3FFF encodes a 1-dword pad).
constexpr uint32_t cp_p3_nop1() {
    return cp_p3(kP3_NOP, 0x3FFFu);
}

} // namespace amdgpu
