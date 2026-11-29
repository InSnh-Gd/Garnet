#include "vcn_v5_0_0.h"

#include <cstdio>
#include <cstring>

using namespace amdgpu::vcn5;

static bool check(bool ok, const char *message) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", message);
    return ok;
}

int main() {
    constexpr uint64_t stack = 0x8123456000;
    constexpr uint64_t shared = 0x89abcdef000;
    constexpr uint32_t addrConfig = 0x251;
    uint32_t first[kDpgSramBytes / sizeof(uint32_t)] {};
    uint32_t second[kDpgSramBytes / sizeof(uint32_t)] {};
    const size_t count = build_dpg_image(0x7f00, stack, shared, addrConfig, first);
    const size_t otherCount = build_dpg_image(0x120c0, stack, shared, addrConfig, second);
    bool ok = check(count == 46 && otherCount == count &&
                    std::memcmp(first, second, count * sizeof(uint32_t)) == 0,
                    "both SOC apertures produce the same VCN-local register stream");
    const uint32_t windows[] = {
        0x2cf, 0, 0x2d0, 0, 0x1c0, 0, 0x1c1, 0,
        0x2fb, 0, 0x2fc, 0, 0x1c2, 0, 0x1c3, 128 * 1024,
        0x2ff, 0x23476000, 0x300, 0x81, 0x1c4, 0, 0x1c5, 512 * 1024,
        0x2cb, 0xbcdef000, 0x2cc, 0x89a, 0x1d2, 0, 0x1d3, 4096,
        0x42, addrConfig,
    };
    ok &= check(count >= 6 + sizeof(windows) / sizeof(uint32_t) &&
                std::memcmp(first + 6, windows, sizeof(windows)) == 0,
                "PSP relocation slots and live context/shared windows use the expected layout");
    ok &= check(build_dpg_image(0x20000, stack, shared, addrConfig, second) == 0 &&
                build_dpg_image(0x7f00, stack + 1, shared, addrConfig, second) == 0,
                "unmapped register ranges and unaligned memory windows are rejected");

    constexpr uint64_t firmware = 0x8274567000;
    const auto direct = memory_windows(stack, shared, addrConfig, firmware, 0x6b000);
    ok &= check(direct.writes[0].reg == 0x2cf && direct.writes[0].value == 0x74567000 &&
                direct.writes[1].value == 0x82 && direct.writes[3].value == 0x6b000 &&
                direct.writes[4].value == 0x23456000 && direct.writes[5].value == 0x81,
                "static power gating programs the PSP firmware and stack addresses directly");

    const auto onFirst = static_pg_step(true, 0), onLast = static_pg_step(true, 3);
    const auto offFirst = static_pg_step(false, 0), offLast = static_pg_step(false, 3);
    ok &= check(onFirst.config == 0x40 && onFirst.mask == 0x8 && onFirst.status == 0 &&
                onLast.config == 0x2000 && onLast.mask == 0x40 && onLast.status == 0x40 &&
                offFirst.config == 0x2000 && offFirst.status == 0x40 &&
                offLast.config == 0x80 && offLast.mask == 0x8 && offLast.status == 0x8,
                "static power gating powers ONO2 first and shuts it off last");

    VramLayout layout {};
    ok &= check(make_vram_layout(stack, 0xc8000, layout) &&
                layout.shared == stack + 0xa0000 && layout.ring == stack + 0xa1000 &&
                layout.sram == stack + 0xa2000 && layout.fence == stack + 0xa2200 &&
                layout.probeIb == stack + 0xa3000 && layout.probeScratch == stack + 0xa4000 &&
                layout.probePageTable == stack + 0xc4000,
                "firmware, ring, and probe buffers have distinct aligned windows");
    ok &= check(!make_vram_layout(stack, 0xc7fff, layout) &&
                !make_vram_layout(stack + 4, 0xc8000, layout) &&
                !make_vram_layout(0xfffffffffff00000ull, UINT64_MAX, layout),
                "VRAM layout rejects truncated backing, misalignment and addresses outside the hardware range");

    uint8_t bytes[kFwSharedBytes] {};
    const auto fwShared = make_fw_shared();
    std::memcpy(bytes, &fwShared, sizeof(fwShared));
    ok &= check(bytes[0] == 4 && bytes[1] == 8 && bytes[16] == 1 && bytes[17] == 3 && bytes[120] == 0,
                "firmware shared header enables the dGPU unified queue with reset and hold-off asserted");

    IdleGate idle;
    idle.arm(500);
    ok &= check(!idle.ready(499, 4, 4) && !idle.ready(500, 4, 5) && idle.ready(500, 5, 5),
                "power-down requires both the idle deadline and every emitted fence to retire");
    idle.cancel();
    ok &= check(!idle.ready(501, 5, 5), "a stale timer cannot power down after new activity");
    return ok ? 0 : 1;
}
