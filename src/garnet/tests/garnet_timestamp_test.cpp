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
    // Upstream Linux smuio_14_0_2_offset.h (Navi 44 GC 12.0.0 + Navi 48 GC 12.0.1):
    // 0x002d/0x002e are live GOLDEN_TSC_COUNT_{UPPER,LOWER}; 0x0030/0x0031 are
    // SOC_GOLDEN_TSC_SHADOW_LOWER / SOC_GAP_PWROK (static 0x00044938 / 0x00000001).
    static_assert(amdgpu::SMUIORegs::GOLDEN_TSC_BASE_IDX == 1,
                  "SMUIO 14.0.2 Golden TSC lives in segment 1 (BASE_IDX = 1)");
    static_assert(amdgpu::SMUIORegs::GOLDEN_TSC_COUNT_UPPER == 0x002du,
                  "SMUIO 14.0.2 regGOLDEN_TSC_COUNT_UPPER must be 0x002d, not 0x0030 shadow");
    static_assert(amdgpu::SMUIORegs::GOLDEN_TSC_COUNT_LOWER == 0x002eu,
                  "SMUIO 14.0.2 regGOLDEN_TSC_COUNT_LOWER must be 0x002e, not 0x0031 pwrok");

    // 0. Regression guard: reads live +0x002d/+0x002e counter and ignores static +0x0030/+0x0031.
    {
        uint32_t liveLo = 0x10000000u;
        auto rd = [&](uint32_t reg) -> uint32_t {
            if (reg == kSmuioSeg1 + 0x002du) return 0x00000007u;
            if (reg == kSmuioSeg1 + 0x002eu) {
                liveLo += 10000000u; // +100 ms at 100 MHz
                return liveLo;
            }
            if (reg == kSmuioSeg1 + 0x0030u) return 0x00044938u; // SOC_GOLDEN_TSC_SHADOW_LOWER
            if (reg == kSmuioSeg1 + 0x0031u) return 0x00000001u; // SOC_GAP_PWROK
            return 0xFFFFFFFFu;
        };
        const auto t1 = read_gpu_timestamp_64(true, false, false, kSmuioSeg1, kRmmioSize, rd);
        const auto t2 = read_gpu_timestamp_64(true, false, false, kSmuioSeg1, kRmmioSize, rd);
        check(t1.status == Status::Ok && t2.status == Status::Ok &&
              (t2.ticks - t1.ticks) == 10000000ull,
              "SMUIO 14.0.2 Golden TSC reads live +0x002d/+0x002e and advances monotonically");
    }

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
