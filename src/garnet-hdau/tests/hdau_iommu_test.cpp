// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// ASan+UBSan host regression suite for GarnetHDAU PCI Function 1 (1002:ab40)
// independent AppleVTD IOMapper policy and 128-byte HDA DMA segment validation.

#include "amd/garnet_dma_mapper_pure.h"

#include <cstdio>

namespace {

int gPassed = 0;
int gFailed = 0;

void check(bool cond, const char *msg) {
    if (cond) {
        ++gPassed;
    } else {
        ++gFailed;
        std::fprintf(stderr, "FAIL: %s\n", msg);
    }
}

} // namespace

int main() {
    using namespace garnet_dma;

    // 1. PCI Func 1 device-level IOMapper binding (multi-DRHD independent domain).
    const auto f1Dev = resolve_mapper_policy(false, 1u, true, true);
    check(f1Dev.mode == DmaMapperMode::ActiveDeviceMapper &&
          f1Dev.iommuActive && f1Dev.domainBound && f1Dev.admitLoad,
          "GarnetHDAU Func 1 binds independent device IOMapper by default");

    // 2. Fail-closed when garnet-iommu=0 while AppleVTD is active on Func 1.
    const auto f1Refused = resolve_mapper_policy(true, 0u, false, true);
    check(f1Refused.mode == DmaMapperMode::RefusedKillSwitchWithIommu && !f1Refused.admitLoad,
          "GarnetHDAU Func 1 fails closed on garnet-iommu=0 with active AppleVTD");
    check(!allow_physical_fallback(f1Dev.iommuActive),
          "GarnetHDAU Func 1 forbids raw physical DMA bypass under AppleVTD");

    // 3. CORB/RIRB (4 KiB), BDL (4 KiB), PCM (192 KiB) 128-byte alignment & 32/64-bit bounds.
    constexpr uint64_t kPcmBytes = 192ull * 1024ull;
    check(validate_dma_segment(0x00000000D0000080ull, 4096ull, 4096ull, 128ull, 32u),
          "32-bit HDAU CORB/RIRB 128B-aligned IOVA accepted");
    check(!validate_dma_segment(0x00000000D0000040ull, 4096ull, 4096ull, 128ull, 32u),
          "64B-misaligned HDAU IOVA rejected");
    check(!validate_dma_segment(0x0000000100000000ull, kPcmBytes, kPcmBytes, 128ull, 32u),
          "above-4G PCM IOVA rejected on 32-bit HDAU");
    check(validate_dma_segment(0x0000000180000000ull, kPcmBytes, kPcmBytes, 128ull, 64u),
          "64-bit HDAU accepts high PCM IOVA");
    check(!validate_dma_segment(0x0000000180000000ull, kPcmBytes - 4096ull, kPcmBytes, 128ull, 64u),
          "short PCM segment rejected");

    // 4. IOMapper::gSystem sentinel guards used when Function 1 binds after GarnetDriver.
    check(!system_mapper_is_pending_sentinel(0u) && !system_mapper_ptr_valid(0u),
          "GarnetHDAU treats null gSystem as settled no-IOMMU");
    check(system_mapper_is_pending_sentinel(1u) && !system_mapper_ptr_valid(1u),
          "GarnetHDAU refuses to dereference kUnknown(1) sentinel");
    check(system_mapper_is_pending_sentinel(2u) && !system_mapper_ptr_valid(2u),
          "GarnetHDAU refuses to dereference kHasMapper(2) sentinel");
    check(!system_mapper_is_pending_sentinel(static_cast<uintptr_t>(0xffffff8020001000ull)) &&
          system_mapper_ptr_valid(static_cast<uintptr_t>(0xffffff8020001000ull)),
          "GarnetHDAU accepts aligned live IOMapper pointer");

    std::printf("hdau_iommu_test: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed == 0 ? 0 : 1;
}
