#include "vcn_v5_0_0.h"

namespace amdgpu::vcn5 {
namespace {

enum Register : uint32_t {
    GfxAddrConfig = 0x0042,
    MasterInterrupt = 0x0121,
    CacheOffset0 = 0x01c0, CacheSize0 = 0x01c1,
    CacheOffset1 = 0x01c2, CacheSize1 = 0x01c3,
    CacheOffset2 = 0x01c4, CacheSize2 = 0x01c5,
    NonCacheOffset0 = 0x01d2, NonCacheSize0 = 0x01d3,
    VcpuControl = 0x01d6,
    NonCacheBarLo = 0x02cb, NonCacheBarHi = 0x02cc,
    CacheBar0Lo = 0x02cf, CacheBar0Hi = 0x02d0,
    CacheBar1Lo = 0x02fb, CacheBar1Hi = 0x02fc,
    CacheBar2Lo = 0x02ff, CacheBar2Hi = 0x0300,
    LmiControl2 = 0x032e, LmiControl = 0x0330,
};

constexpr uint32_t kVcpuClock = (0xffu << 20) | (1u << 9);
constexpr uint32_t kVcpuReset = 1u << 28;
constexpr uint32_t kVcpuInterrupt = 1u << 1;
constexpr uint32_t kLmiSettings = 0x00307308;
constexpr uint32_t kLmiOutstandingWrites = 0x1fu << 17;

bool dpg_video_offset(uint32_t baseDword, uint32_t reg, uint32_t &offset) {
    constexpr uint32_t videoApertures[] = {0x1fc00, 0x48300};
    constexpr uint32_t aonApertures[] = {0x1f800, 0x48000};
    constexpr uint32_t videoBytes = 0x2600, aonBytes = 0x600, aonIpOffset = 0x30000;
    const uint32_t address = static_cast<uint32_t>((uint64_t{baseDword} + reg) * 4 & 0xfffffu);
    for (uint32_t aperture : videoApertures) {
        if (address >= aperture && address - aperture < videoBytes) {
            offset = (address - aperture) / 4;
            return true;
        }
    }
    for (uint32_t aperture : aonApertures) {
        if (address >= aperture && address - aperture < aonBytes) {
            offset = (address - aperture + aonIpOffset) / 4;
            return true;
        }
    }
    return false;
}

} // namespace

bool make_vram_layout(uint64_t stack, uint64_t bytes, VramLayout &out) {
    out = {};
    constexpr uint64_t addressLimit = 1ull << 48;
    if (!stack || (stack & (kFwSharedBytes - 1)) || bytes < kVramBytes ||
        stack >= addressLimit || bytes > addressLimit - stack) return false;
    const uint64_t shared = stack + kVcpuStackBytes + kVcpuContextBytes;
    const uint64_t ring = shared + kFwSharedBytes;
    const uint64_t sram = ring + kRingBytes;
    const uint64_t probeIb = sram + 4096;
    const uint64_t probeScratch = probeIb + 4096;
    out = {shared, ring, sram, sram + kDpgSramBytes, probeIb, probeScratch, probeScratch + kProbeScratchBytes};
    return true;
}

FwShared make_fw_shared() {
    FwShared header {};
    header.present = (1u << 2) | (1u << 11);
    header.queueEnabled = 1;
    header.queueMode = kQueueReset | kQueueHoldOff;
    return header;
}

MemoryWindows memory_windows(uint64_t stack, uint64_t shared, uint32_t addrConfig,
                             uint64_t firmware, uint32_t firmwareBytes) {
    const uint64_t context = stack + kVcpuStackBytes;
    const uint64_t stackBar = firmware ? stack : 0;
    return {{
        {CacheBar0Lo, static_cast<uint32_t>(firmware)}, {CacheBar0Hi, static_cast<uint32_t>(firmware >> 32)},
        {CacheOffset0, 0}, {CacheSize0, firmwareBytes},
        {CacheBar1Lo, static_cast<uint32_t>(stackBar)}, {CacheBar1Hi, static_cast<uint32_t>(stackBar >> 32)},
        {CacheOffset1, 0}, {CacheSize1, kVcpuStackBytes},
        {CacheBar2Lo, static_cast<uint32_t>(context)}, {CacheBar2Hi, static_cast<uint32_t>(context >> 32)},
        {CacheOffset2, 0}, {CacheSize2, kVcpuContextBytes},
        {NonCacheBarLo, static_cast<uint32_t>(shared)}, {NonCacheBarHi, static_cast<uint32_t>(shared >> 32)},
        {NonCacheOffset0, 0}, {NonCacheSize0, kFwSharedBytes}, {GfxAddrConfig, addrConfig},
    }};
}

StaticPgStep static_pg_step(bool on, uint32_t step) {
    const uint32_t island = on ? step : kStaticPgSteps - 1 - step;
    const uint32_t mask = 1u << (3 + island);
    const uint32_t config = on && island == 0 ? 1u : 2u;
    return {config << (6 + 2 * island), mask, on && island == 0 ? 0u : mask};
}

size_t build_dpg_image(uint32_t videoBaseDword, uint64_t stack, uint64_t shared,
                       uint32_t addrConfig, uint32_t (&image)[kDpgSramBytes / sizeof(uint32_t)]) {
    if (!stack || !shared || ((stack | shared) & (kFwSharedBytes - 1)) ||
        stack > UINT64_MAX - kVcpuStackBytes - kVcpuContextBytes ||
        shared > UINT64_MAX - kFwSharedBytes) return 0;
    const RegisterWrite before[] = {
        {VcpuControl, kVcpuClock | kVcpuReset}, {MasterInterrupt, 0}, {LmiControl, kLmiSettings},
    };
    const auto windows = memory_windows(stack, shared, addrConfig, 0, 0);
    const RegisterWrite after[] = {
        {VcpuControl, kVcpuClock}, {LmiControl2, kLmiOutstandingWrites}, {MasterInterrupt, kVcpuInterrupt},
    };
    static_assert(sizeof(before) + sizeof(windows) + sizeof(after) <= kDpgSramBytes);
    size_t used = 0;
    const auto emit = [&](const auto &writes) {
        for (const auto &write : writes) {
            if (!dpg_video_offset(videoBaseDword, write.reg, image[used])) return false;
            image[used + 1] = write.value;
            used += 2;
        }
        return true;
    };
    if (!emit(before) || !emit(windows.writes) || !emit(after)) return 0;
    return used;
}

} // namespace amdgpu::vcn5
