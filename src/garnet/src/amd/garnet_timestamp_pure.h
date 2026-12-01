#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amdgpu_ip.h"

namespace amdgpu::timestamp {

constexpr uint32_t kMaxLatchRetries = 8u;

enum class Status : uint8_t {
    Ok = 0,
    DeviceNotReady = 1,
    DeviceHung = 2,
    BaseUnresolved = 3,
    OutOfBounds = 4,
    BusDead = 5,
    LatchTimeout = 6,
};

struct ReadResult {
    Status   status   { Status::DeviceNotReady };
    uint64_t ticks    { 0ull };
    uint32_t attempts { 0u };
};

// High-low-high 64-bit hardware GPU timestamp counter latch (SMUIO v14.0.2 Golden TSC,
// 100 MHz REFCLK domain shared by Navi 44 GC 12.0.0 and Navi 48 GC 12.0.1).
// Rejects hung/suspended/quarantined state, out-of-range BAR5 offsets, bus-dead 0xFFFFFFFF
// upper reads (a 100 MHz counter takes >5,800 years to reach upper 0xFFFFFFFF), and
// non-converging rollover loops fail-closed.
constexpr bool regs_in_rmmio(uint32_t smuioSeg1Base, size_t rmmioSizeBytes) {
    if (smuioSeg1Base == 0u || smuioSeg1Base == 0xFFFFFFFFu) return false;
    const uint64_t hiDw = static_cast<uint64_t>(smuioSeg1Base) + SMUIORegs::GOLDEN_TSC_COUNT_UPPER;
    const uint64_t loDw = static_cast<uint64_t>(smuioSeg1Base) + SMUIORegs::GOLDEN_TSC_COUNT_LOWER;
    if (hiDw > UINT32_MAX || loDw > UINT32_MAX) return false;
    const uint64_t maxEndBytes = ((hiDw > loDw ? hiDw : loDw) + 1ull) * 4ull;
    return maxEndBytes <= static_cast<uint64_t>(rmmioSizeBytes);
}

template <class Rd32>
inline ReadResult read_gpu_timestamp_64(bool deviceActive,
                                        bool hung,
                                        bool gfxoffQuarantined,
                                        uint32_t smuioSeg1Base,
                                        size_t rmmioSizeBytes,
                                        Rd32 rd32) {
    ReadResult res {};
    if (!deviceActive) {
        res.status = Status::DeviceNotReady;
        return res;
    }
    if (hung || gfxoffQuarantined) {
        res.status = Status::DeviceHung;
        return res;
    }
    if (smuioSeg1Base == 0u || smuioSeg1Base == 0xFFFFFFFFu) {
        res.status = Status::BaseUnresolved;
        return res;
    }
    if (!regs_in_rmmio(smuioSeg1Base, rmmioSizeBytes)) {
        res.status = Status::OutOfBounds;
        return res;
    }

    const uint32_t hiReg = smuioSeg1Base + SMUIORegs::GOLDEN_TSC_COUNT_UPPER;
    const uint32_t loReg = smuioSeg1Base + SMUIORegs::GOLDEN_TSC_COUNT_LOWER;
    for (uint32_t attempt = 1u; attempt <= kMaxLatchRetries; ++attempt) {
        res.attempts = attempt;
        const uint32_t hiPre = rd32(hiReg);
        if (hiPre == 0xFFFFFFFFu) {
            res.status = Status::BusDead;
            return res;
        }
        const uint32_t lo = rd32(loReg);
        const uint32_t hiPost = rd32(hiReg);
        if (hiPost == 0xFFFFFFFFu) {
            res.status = Status::BusDead;
            return res;
        }
        if (hiPre == hiPost) {
            res.status = Status::Ok;
            res.ticks = (static_cast<uint64_t>(hiPost) << 32) | static_cast<uint64_t>(lo);
            return res;
        }
    }

    res.status = Status::LatchTimeout;
    return res;
}

} // namespace amdgpu::timestamp
