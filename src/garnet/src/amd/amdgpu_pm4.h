// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions ported from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_pm4.h,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)

#pragma once

#include <stdint.h>

namespace amdgpu {

constexpr uint32_t kPM4Type3            = 3u;
constexpr uint32_t kPM4OpNop            = 0x10u;
constexpr uint32_t kPM4OpWriteData      = 0x37u;
constexpr uint32_t kPM4OpIndirectBuffer = 0x3Fu;
constexpr uint32_t kPM4OpReleaseMem     = 0x49u;
constexpr uint32_t kPM4OpSetUconfigReg  = 0x79u;
constexpr uint32_t kPM4UconfigStart     = 0xC000u;
constexpr uint32_t kPM4UconfigEnd       = 0xC400u;

static inline constexpr uint32_t pm4_header(uint32_t op, uint32_t countMinus1) {
    return (kPM4Type3 << 30) |
           ((op & 0xFFu) << 8) |
           ((countMinus1 & 0x3FFFu) << 16);
}

static inline constexpr uint32_t pm4_nop() {
    // Single-dword Type-3 NOP (count = 0x3FFF encodes a 1-dword pad).
    return pm4_header(kPM4OpNop, 0x3FFFu);
}

static inline uint32_t pm4_gfx_ib(uint32_t (&packet)[4], uint64_t address,
                                  uint32_t dwords, uint32_t vmid) {
    if ((address & 31ull) != 0ull || (address >> 48) != 0ull || dwords == 0u ||
        (dwords & 7u) != 0u || dwords > 0xFFFFFu || vmid > 15u ||
        address > (1ull << 48) - static_cast<uint64_t>(dwords) * 4ull) {
        return 0u;
    }
    packet[0] = pm4_header(kPM4OpIndirectBuffer, 2u);
    packet[1] = static_cast<uint32_t>(address);
    packet[2] = static_cast<uint32_t>(address >> 32);
    packet[3] = dwords | (vmid << 24);
    return 4u;
}

constexpr uint32_t kPM4WriteDataDstSelMemory = 5u;
constexpr uint32_t kPM4WriteDataEngineME     = 0u;

static inline constexpr uint32_t pm4_write_data_control(uint32_t engineSel,
                                                        uint32_t dstSel,
                                                        bool wrConfirm) {
    // GFX12 WRITE_DATA control word: DST_SEL[11:8], WR_CONFIRM[20], ENGINE_SEL[31:30].
    return ((engineSel & 0x3u) << 30) |
           ((dstSel    & 0xFu) << 8)  |
           (wrConfirm ? (1u << 20) : 0u);
}

constexpr uint32_t kPM4RMEventCacheFlushAndInvTS = 0x14u;
constexpr uint32_t kPM4RMEventIndexFence         = 0x05u;
constexpr uint32_t kPM4RMCachePolicyBypass       = 0x03u;
constexpr uint32_t kPM4RMGCRGL2WB                = (1u << 21);
constexpr uint32_t kPM4RMGCRSeq                  = (1u << 22);

constexpr uint32_t kPM4RMDataSel32     = 1u;
constexpr uint32_t kPM4RMDataSel64     = 2u;
constexpr uint32_t kPM4RMIntSelNone    = 0u;
constexpr uint32_t kPM4RMIntSelSendInt = 2u;

static inline constexpr uint32_t pm4_release_mem_dw1() {
    return (kPM4RMEventCacheFlushAndInvTS & 0x3Fu) |
           ((kPM4RMEventIndexFence & 0xFu) << 8) |
           kPM4RMGCRGL2WB |
           kPM4RMGCRSeq |
           ((kPM4RMCachePolicyBypass & 0x3u) << 25);
}

static inline constexpr uint32_t pm4_release_mem_dw2(uint32_t dataSel, uint32_t intSel) {
    return ((dataSel & 0x7u) << 29) | ((intSel & 0x3u) << 24);
}

static inline uint32_t pm4_build_fence(uint32_t (&packet)[10], uint64_t address,
                                       uint64_t value, bool write64, bool interrupt) {
    packet[0] = pm4_nop();
    packet[1] = pm4_nop();
    packet[2] = pm4_header(kPM4OpReleaseMem, 6u);
    packet[3] = pm4_release_mem_dw1();
    packet[4] = pm4_release_mem_dw2(
        write64 ? kPM4RMDataSel64 : kPM4RMDataSel32,
        interrupt ? kPM4RMIntSelSendInt : kPM4RMIntSelNone);
    packet[5] = static_cast<uint32_t>(address);
    packet[6] = static_cast<uint32_t>(address >> 32);
    packet[7] = static_cast<uint32_t>(value);
    packet[8] = static_cast<uint32_t>(value >> 32);
    packet[9] = 0u;
    return 10u;
}

} // namespace amdgpu
