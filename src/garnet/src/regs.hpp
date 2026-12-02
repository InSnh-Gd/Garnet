// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Fixed BAR5 indirect MMIO, NBIF memory-size, MP0/PSP scratch, MP1/SMU mailbox,
// and on-die IP discovery TMR register constants for RDNA 4.

#pragma once

#include <stdint.h>

namespace rdna4 {
namespace regs {

// BAR5 indirect register/VRAM window (dword offsets).
constexpr uint32_t kMmIndex          = 0x0000u;
constexpr uint32_t kMmData           = 0x0001u;
constexpr uint32_t kMmIndexHi        = 0x0006u;
constexpr uint32_t kMmIndexVramBit   = 0x80000000u;

// NBIF hardware VRAM size strap (MiB).
constexpr uint32_t kRccConfigMemsize = 0x0DE3u;

// On-die IP discovery table location from end of VRAM.
constexpr uint64_t kDiscoveryTmrFromEnd = 0x10000ull; // 64 KiB
constexpr uint32_t kDiscoveryTmrSize    = 0x2800u;    // 10 KiB

// MP0 / PSP fixed scratch & mailbox offsets (relative to MP0 seg 0).
constexpr uint32_t kMp0C2pMsg35      = 0x0063u;
constexpr uint32_t kMp0C2pMsg36      = 0x0064u;
constexpr uint32_t kMp0C2pMsg64      = 0x0080u;
constexpr uint32_t kMp0C2pMsg81      = 0x0091u;
constexpr uint32_t kMp0Scratch0      = 0x0094u;
constexpr uint32_t kMp0Scratch1      = 0x0095u;
constexpr uint32_t kMp0Scratch2      = 0x0096u;

// MP1 / SMU mailbox offsets (relative to MP1 seg 1).
constexpr uint32_t kMp1C2pMsg66      = 0x0082u;
constexpr uint32_t kMp1C2pMsg82      = 0x0092u;
constexpr uint32_t kMp1C2pMsg90      = 0x009Au;

} // namespace regs

// Compatibility aliases used by cold_post.cpp (BAR5 dword indices).
constexpr uint32_t kMMIndexDword   = regs::kMmIndex;
constexpr uint32_t kMMDataDword    = regs::kMmData;
constexpr uint32_t kMMIndexHiDword = regs::kMmIndexHi;

} // namespace rdna4
