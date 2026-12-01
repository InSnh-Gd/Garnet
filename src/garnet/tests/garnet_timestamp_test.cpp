#include "amd/garnet_timestamp_pure.h"
#include "GarnetNativeABI.h"

#include <cstdio>
#include <cstdint>

static int gFail = 0, gRun = 0;

static void check(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

int main() {
    using namespace amdgpu::timestamp;
    constexpr uint32_t kSmuioSeg1 = 0x16A00u;
    constexpr size_t   kRmmioSize = 2u * 1024u * 1024u;
    constexpr uint32_t kHiReg = kSmuioSeg1 + amdgpu::SMUIORegs::GOLDEN_TSC_COUNT_UPPER;
    constexpr uint32_t kLoReg = kSmuioSeg1 + amdgpu::SMUIORegs::GOLDEN_TSC_COUNT_LOWER;

    static_assert(RDNA4N_ABI_VERSION == 1u, "major ABI stays 1");
    static_assert(RDNA4N_ABI_MINOR >= 16u, "minor ABI covers timestamp query");
    static_assert(RDNA4N_SEL_QUERY_TIMESTAMP == 32u, "timestamp selector is 32");
    static_assert(RDNA4N_CAP_TIMESTAMP == (1u << 14), "timestamp capability bit is bit 14");

    // 1. Steady 64-bit read latches in 1 attempt.
    {
        uint32_t hiVal = 0x00000012u;
        uint32_t loVal = 0x3456789Au;
        const auto res = read_gpu_timestamp_64(true, false, false, kSmuioSeg1, kRmmioSize,
            [&](uint32_t reg) -> uint32_t {
                if (reg == kHiReg) return hiVal;
                if (reg == kLoReg) return loVal;
                return 0xFFFFFFFFu;
            });
        check(res.status == Status::Ok && res.attempts == 1u &&
              res.ticks == 0x000000123456789Aull,
              "steady 64-bit Golden TSC read latches cleanly in 1 pass");
    }

    // 2. 32-bit low-word rollover mid-read triggers retry and returns consistent post-wrap value.
    {
        int hiReads = 0;
        int loReads = 0;
        const auto res = read_gpu_timestamp_64(true, false, false, kSmuioSeg1, kRmmioSize,
            [&](uint32_t reg) -> uint32_t {
                if (reg == kHiReg) {
                    ++hiReads;
                    // Pass 1: hiPre=5, hiPost=6 (rollover!). Pass 2: hiPre=6, hiPost=6.
                    return (hiReads == 1) ? 5u : 6u;
                }
                if (reg == kLoReg) {
                    ++loReads;
                    // Pass 1 saw pre-wrap 0xFFFFFFFE; Pass 2 sees post-wrap 0x00000004.
                    return (loReads == 1) ? 0xFFFFFFFEu : 0x00000004u;
                }
                return 0xFFFFFFFFu;
            });
        check(res.status == Status::Ok && res.attempts == 2u &&
              res.ticks == ((6ull << 32) | 0x00000004ull),
              "high-low-high latch retries across 32-bit wrap without tearing");
    }

    // 3. Persistent upper-word instability fails closed after kMaxLatchRetries.
    {
        uint32_t tick = 10u;
        const auto res = read_gpu_timestamp_64(true, false, false, kSmuioSeg1, kRmmioSize,
            [&](uint32_t reg) -> uint32_t {
                return (reg == kHiReg) ? (++tick) : 0x100u;
            });
        check(res.status == Status::LatchTimeout && res.attempts == kMaxLatchRetries && res.ticks == 0ull,
              "non-converging upper counter fails closed with LatchTimeout");
    }

    // 4. Bus-dead 0xFFFFFFFF upper read fails closed immediately.
    {
        const auto res = read_gpu_timestamp_64(true, false, false, kSmuioSeg1, kRmmioSize,
            [](uint32_t) -> uint32_t { return 0xFFFFFFFFu; });
        check(res.status == Status::BusDead && res.attempts == 1u && res.ticks == 0ull,
              "bus-dead 0xFFFFFFFF upper read fails closed");
    }

    // 5. Hung, suspended, GFXOFF-quarantined, unresolved SMUIO, and out-of-bounds BAR5 fail closed.
    {
        bool touched = false;
        auto rd = [&](uint32_t) -> uint32_t { touched = true; return 1u; };
        check(read_gpu_timestamp_64(false, false, false, kSmuioSeg1, kRmmioSize, rd).status == Status::DeviceNotReady,
              "suspended / inactive device fails closed before MMIO");
        check(read_gpu_timestamp_64(true, true, false, kSmuioSeg1, kRmmioSize, rd).status == Status::DeviceHung,
              "hung device fails closed before MMIO");
        check(read_gpu_timestamp_64(true, false, true, kSmuioSeg1, kRmmioSize, rd).status == Status::DeviceHung,
              "GFXOFF-quarantined device fails closed before MMIO");
        check(read_gpu_timestamp_64(true, false, false, 0u, kRmmioSize, rd).status == Status::BaseUnresolved,
              "unresolved zero SMUIO base fails closed");
        check(read_gpu_timestamp_64(true, false, false, 0xFFFFFFFFu, kRmmioSize, rd).status == Status::BaseUnresolved,
              "unresolved sentinel SMUIO base fails closed");
        check(read_gpu_timestamp_64(true, false, false, kSmuioSeg1, 0x40000u, rd).status == Status::OutOfBounds,
              "SMUIO segment beyond BAR5 size fails closed");
        check(read_gpu_timestamp_64(true, false, false, 0xFFFFFFF0u, kRmmioSize, rd).status == Status::OutOfBounds,
              "32-bit offset overflow fails closed");
        check(!touched, "all pre-flight guard rejections perform zero MMIO reads");
    }

    std::printf("garnet_timestamp_test: %d/%d passed\n", gRun - gFail, gRun);
    return gFail == 0 ? 0 : 1;
}
