//
//  thm_telemetry_pure.h - lockless pure-integer decoder & cache helpers for
//  AMD THM (IP discovery THM_HWID = 15, thm_14_0_2) temperature & fan RPM.
//
//  Register offsets and bitfields from Linux:
//    drivers/gpu/drm/amd/include/asic_reg/thm/thm_14_0_2_offset.h
//    drivers/gpu/drm/amd/include/asic_reg/thm/thm_14_0_2_sh_mask.h
//    drivers/gpu/drm/amd/pm/swsmu/smu11/smu_v11_0.c (smu_v11_0_get_fan_speed_rpm)
//
//  Never hardcodes a chip base address; callers must supply the discovered
//  IPBlock::THM BASE_IDX 0 dword base and fail closed when absent.
//
#pragma once

#include <stdint.h>

namespace garnetthm {

constexpr uint64_t kCacheIntervalNs      = 2000000000ull;  // >= 2 s rate limit
// Primary fan RPM comes directly from SMU METRICS_CURR_FANSPEED (AvgFanRpm) when available.
// Fallback THM CG_TACH_STATUS uses the 25 MHz crystal tach numerator (2500 * 60 * 10000).
constexpr uint64_t kTachCrystalNumerator = 2500ull * 60ull * 10000ull;
constexpr uint32_t kMaxPlausibleRpm      = 25000u;
constexpr int32_t  kMinPlausibleTempC    = -40;
constexpr int32_t  kMaxPlausibleTempC    = 150;

constexpr uint32_t kCurTempShift         = 21u;
constexpr uint32_t kCurTempMask          = 0xFFE00000u;
constexpr uint32_t kCurTempRangeSelMask  = 0x00080000u;

constexpr bool reg_byte_offset(uint32_t thmBaseDword, uint32_t regDword,
                               uint64_t mmioSizeBytes, uint32_t *outByteOff) {
    if (!outByteOff || thmBaseDword == 0u || thmBaseDword == 0xFFFFFFFFu) return false;
    if (regDword > 0x3FFFFFFFu || thmBaseDword > 0x3FFFFFFFu - regDword) return false;
    const uint64_t byteOff = static_cast<uint64_t>(thmBaseDword + regDword) * 4ull;
    if (byteOff + 4ull > mmioSizeBytes || byteOff > 0xFFFFFFFFull) return false;
    *outByteOff = static_cast<uint32_t>(byteOff);
    return true;
}

// Decode THM_TCON_CUR_TMP (THM[0] + 0x0000):
//   bits [31:21] = CUR_TEMP (11-bit unsigned, 1/8 C per LSB)
//   bit  [19]    = CUR_TEMP_RANGE_SEL (if set, subtract 49 C)
// Fails closed on all-zero / all-ones MMIO reads or out-of-range values.
constexpr bool decode_temp_c(uint32_t raw, int32_t *outTempC) {
    if (!outTempC || raw == 0u || raw == 0xFFFFFFFFu) return false;
    const uint32_t curRaw = (raw & kCurTempMask) >> kCurTempShift;
    if (curRaw == 0u) return false;
    const bool rangeSel = (raw & kCurTempRangeSelMask) != 0u;
    const int32_t tempC = static_cast<int32_t>(curRaw >> 3u) - (rangeSel ? 49 : 0);
    if (tempC < kMinPlausibleTempC || tempC > kMaxPlausibleTempC) return false;
    *outTempC = tempC;
    return true;
}

// Decode CG_TACH_STATUS (THM[0] + 0x0015):
//   0xFFFFFFFF -> bus/MMIO fault (invalid)
//   0          -> 0 RPM (zero-RPM fan-stop mode, valid)
//   nonzero    -> (25 MHz * 60) / tach_period, rejected if > kMaxPlausibleRpm
constexpr bool decode_fan_rpm(uint32_t tachStatus, uint32_t *outRpm) {
    if (!outRpm || tachStatus == 0xFFFFFFFFu) return false;
    if (tachStatus == 0u) {
        *outRpm = 0u;
        return true;
    }
    const uint64_t rpm = kTachCrystalNumerator / static_cast<uint64_t>(tachStatus);
    if (rpm > kMaxPlausibleRpm) return false;
    *outRpm = static_cast<uint32_t>(rpm);
    return true;
}

// SMU-first fan RPM resolution:
//   1. Prefer direct SMU METRICS_CURR_FANSPEED (AvgFanRpm) whenever valid and non-zero.
//   2. Fall back to THM CG_TACH_STATUS crystal tach decoding when SMU RPM is unavailable or zero.
//   3. Preserve valid SMU zero-RPM fan-stop (0 RPM) if tach MMIO is unavailable.
constexpr bool resolve_fan_rpm(bool smuValid, uint32_t smuRpm, uint32_t tachStatus,
                               uint32_t *outRpm, bool *outUsedSmu = nullptr) {
    if (!outRpm) return false;
    if (smuValid && smuRpm > 0u && smuRpm <= kMaxPlausibleRpm) {
        *outRpm = smuRpm;
        if (outUsedSmu) *outUsedSmu = true;
        return true;
    }
    uint32_t tachRpm = 0u;
    if (decode_fan_rpm(tachStatus, &tachRpm)) {
        *outRpm = tachRpm;
        if (outUsedSmu) *outUsedSmu = false;
        return true;
    }
    if (smuValid && smuRpm == 0u) {
        *outRpm = 0u;
        if (outUsedSmu) *outUsedSmu = true;
        return true;
    }
    return false;
}

constexpr bool cache_fresh(bool hasSample, uint64_t lastNs, uint64_t nowNs,
                           uint64_t minIntervalNs = kCacheIntervalNs) {
    return hasSample && nowNs >= lastNs && (nowNs - lastNs) < minIntervalNs;
}

// Lockless seqlock cache using atomic relaxed accesses on every payload field
// so concurrent readers never incur data-race UB while a writer updates fields.
struct Cache {
    uint32_t seq        { 0u };
    uint64_t lastReadNs { 0u };
    int32_t  tempC      { 0 };
    uint32_t fanRpm     { 0u };
    uint32_t validMask  { 0u };
    uint8_t  hasSample  { 0u };
};

inline void cache_write(Cache &c, uint64_t nowNs, int32_t tempC, uint32_t fanRpm, uint32_t validMask) {
    const uint32_t s = __atomic_load_n(&c.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&c.seq, s + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.tempC, tempC, __ATOMIC_RELAXED);
    __atomic_store_n(&c.fanRpm, fanRpm, __ATOMIC_RELAXED);
    __atomic_store_n(&c.validMask, validMask, __ATOMIC_RELAXED);
    __atomic_store_n(&c.lastReadNs, nowNs, __ATOMIC_RELAXED);
    __atomic_store_n(&c.hasSample, static_cast<uint8_t>(1u), __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.seq, s + 2u, __ATOMIC_RELEASE);
}

inline bool cache_read(const Cache &c, bool *outHas, uint64_t *outTs,
                       int32_t *outT, uint32_t *outF, uint32_t *outV) {
    for (uint32_t tries = 0; tries < 8u; ++tries) {
        const uint32_t s1 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) continue;
        const bool has = __atomic_load_n(&c.hasSample, __ATOMIC_RELAXED) != 0u;
        const uint64_t ts = __atomic_load_n(&c.lastReadNs, __ATOMIC_RELAXED);
        const int32_t t = __atomic_load_n(&c.tempC, __ATOMIC_RELAXED);
        const uint32_t f = __atomic_load_n(&c.fanRpm, __ATOMIC_RELAXED);
        const uint32_t v = __atomic_load_n(&c.validMask, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            *outHas = has;
            *outTs = ts;
            *outT = t;
            *outF = f;
            *outV = v;
            return true;
        }
    }
    return false;
}

} // namespace garnetthm
