//
//  garnet_telemetry_pure.h - lockless telemetry v2 seqlock cache, SMU/THM/memory
//  decoding, demand-triggered refresh gating, and per-session GPU time accounting.
//
#pragma once

#include <stdint.h>
#include "../GarnetMetalOps.h"
#include "garnet_multisession_pure.h"
#include "thm_telemetry_pure.h"

namespace garnet_telem {

constexpr uint64_t kRefreshIntervalNs       = 1000000000ull; // 1 s active poll ceiling
constexpr uint32_t kMaxPlausibleClockMhz    = 5000u;
constexpr uint32_t kMaxPlausiblePowerW      = 1500u;
constexpr uint32_t kMinPlausibleGfxVoltMv   = 200u;
constexpr uint32_t kMaxPlausibleGfxVoltMv   = 2000u;
constexpr uint32_t kMaxPlausibleGfxCurrMa   = 500000u;

struct SmuTelemetryInput {
    bool     layoutVerified   { false };
    bool     valuesPlausible  { false };
    uint32_t avgGfxActivity   { 0u };
    uint32_t effGfxClkMhz     { 0u };
    uint32_t memClkMhz        { 0u };
    int32_t  edgeTempC        { 0 };
    uint32_t totalBoardPowerW { 0u };
    uint32_t socketPowerW     { 0u };
    uint32_t fanRpm           { 0u };
    uint32_t fanPwmPct        { 0u };
};

constexpr bool needs_refresh(bool hasSample, uint64_t sampleNs, uint64_t nowNs,
                             uint64_t intervalNs = kRefreshIntervalNs) {
    return !hasSample || nowNs < sampleNs || (nowNs - sampleNs) >= intervalNs;
}

constexpr bool should_schedule_refresh(bool ready, bool hung, bool hasSample,
                                       uint64_t sampleNs, uint64_t nowNs,
                                       uint64_t intervalNs = kRefreshIntervalNs) {
    return ready && !hung && needs_refresh(hasSample, sampleNs, nowNs, intervalNs);
}

constexpr bool can_poll_smu(bool ready, bool smuOnline, bool sleepPending,
                            bool wakeUnverified, bool powerQuarantined, bool hung) {
    return ready && smuOnline && !sleepPending && !wakeUnverified && !powerQuarantined && !hung;
}

inline bool decode_smu_sample(const SmuTelemetryInput &in, GarnetTelemetryV2 *out) {
    if (!out) return false;
    *out = GarnetTelemetryV2 {};
    if (!in.layoutVerified || !in.valuesPlausible) return false;

    uint32_t mask = 0u;
    if (in.avgGfxActivity <= 100u) {
        out->device_util_pct = in.avgGfxActivity;
        out->gpu_activity_pct = in.avgGfxActivity;
        mask |= GARNET_TELEM2_DEVICE_UTIL | GARNET_TELEM2_GPU_ACTIVITY;
    }
    if (in.effGfxClkMhz <= kMaxPlausibleClockMhz) {
        out->core_clock_mhz = in.effGfxClkMhz;
        mask |= GARNET_TELEM2_CORE_CLOCK;
    }
    if (in.memClkMhz <= kMaxPlausibleClockMhz) {
        out->mem_clock_mhz = in.memClkMhz;
        mask |= GARNET_TELEM2_MEM_CLOCK;
    }
    if (in.edgeTempC >= garnetthm::kMinPlausibleTempC &&
        in.edgeTempC <= garnetthm::kMaxPlausibleTempC) {
        out->temp_c = in.edgeTempC;
        mask |= GARNET_TELEM2_TEMP;
    }
    const uint32_t powerW = (in.totalBoardPowerW != 0u) ? in.totalBoardPowerW : in.socketPowerW;
    if (powerW > 0u && powerW <= kMaxPlausiblePowerW) {
        out->total_power_w = powerW;
        mask |= GARNET_TELEM2_TOTAL_POWER;
    }
    if (in.fanRpm <= garnetthm::kMaxPlausibleRpm) {
        out->fan_rpm = in.fanRpm;
        mask |= GARNET_TELEM2_FAN_RPM;
    }
    if (in.fanPwmPct <= 100u) {
        out->fan_pct = in.fanPwmPct;
        mask |= GARNET_TELEM2_FAN_PCT;
    }
    out->valid_mask = mask;
    return mask != 0u;
}

inline void apply_thm_fallback(GarnetTelemetryV2 *out, bool hasTemp, int32_t tempC,
                               bool hasFan, uint32_t fanRpm) {
    if (!out) return;
    if ((out->valid_mask & GARNET_TELEM2_TEMP) == 0u && hasTemp) {
        out->temp_c = tempC;
        out->valid_mask |= GARNET_TELEM2_TEMP;
    }
    if ((out->valid_mask & GARNET_TELEM2_FAN_RPM) == 0u && hasFan) {
        out->fan_rpm = fanRpm;
        out->valid_mask |= GARNET_TELEM2_FAN_RPM;
    }
}

inline void apply_ring_busy_fallback(GarnetTelemetryV2 *out, bool ringBusy) {
    if (!out) return;
    if ((out->valid_mask & GARNET_TELEM2_DEVICE_UTIL) == 0u) {
        out->device_util_pct = ringBusy ? 100u : 0u;
        out->valid_mask |= GARNET_TELEM2_DEVICE_UTIL;
    }
}

inline void apply_memory_snapshot(GarnetTelemetryV2 *out,
                                  bool vramKnown, uint64_t realVramBytes,
                                  uint64_t poolFreeBytes, uint64_t poolUsedBytes,
                                  bool sysKnown, uint64_t sysUsedBytes) {
    if (!out) return;
    if (vramKnown && realVramBytes > 0ull) {
        // Report allocator-managed pool accounting directly so un-allocatable boot/firmware
        // reserves (vramBase + kGMCVRAMAllocOffset and kVramHiTotalReserve) are excluded
        // from vramUsedBytes instead of being permanently billed as live VRAM usage.
        const uint64_t freeB = poolFreeBytes <= realVramBytes ? poolFreeBytes : realVramBytes;
        const uint64_t usedB = poolUsedBytes <= realVramBytes ? poolUsedBytes : realVramBytes;
        out->vram_free_bytes = freeB;
        out->vram_used_bytes = usedB;
        out->valid_mask |= GARNET_TELEM2_VRAM_FREE | GARNET_TELEM2_VRAM_USED;
    }
    if (sysKnown) {
        out->sys_used_bytes = sysUsedBytes;
        out->valid_mask |= GARNET_TELEM2_SYS_USED;
    }
}

// Lockless seqlock cache using relaxed atomics on every payload field so
// concurrent IORegistry reads and async SMU writes never incur data-race UB.
struct TelemetryV2Cache {
    uint32_t seq             { 0u };
    uint64_t sampleNs        { 0ull };
    uint8_t  hasSample       { 0u };
    uint32_t validMask       { 0u };
    uint32_t deviceUtilPct   { 0u };
    uint32_t gpuActivityPct  { 0u };
    uint32_t coreClockMhz    { 0u };
    uint32_t memClockMhz     { 0u };
    int32_t  tempC           { 0 };
    uint32_t totalPowerW     { 0u };
    uint32_t fanRpm          { 0u };
    uint32_t fanPct          { 0u };
};

inline void cache_write(TelemetryV2Cache &c, uint64_t nowNs, const GarnetTelemetryV2 &s) {
    const uint32_t seq = __atomic_load_n(&c.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&c.seq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.validMask, s.valid_mask, __ATOMIC_RELAXED);
    __atomic_store_n(&c.deviceUtilPct, s.device_util_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.gpuActivityPct, s.gpu_activity_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.coreClockMhz, s.core_clock_mhz, __ATOMIC_RELAXED);
    __atomic_store_n(&c.memClockMhz, s.mem_clock_mhz, __ATOMIC_RELAXED);
    __atomic_store_n(&c.tempC, s.temp_c, __ATOMIC_RELAXED);
    __atomic_store_n(&c.totalPowerW, s.total_power_w, __ATOMIC_RELAXED);
    __atomic_store_n(&c.fanRpm, s.fan_rpm, __ATOMIC_RELAXED);
    __atomic_store_n(&c.fanPct, s.fan_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.sampleNs, nowNs, __ATOMIC_RELAXED);
    __atomic_store_n(&c.hasSample, static_cast<uint8_t>(1u), __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.seq, seq + 2u, __ATOMIC_RELEASE);
}

inline bool cache_read(const TelemetryV2Cache &c, bool *outHas, uint64_t *outTs,
                       GarnetTelemetryV2 *outSnap) {
    if (!outHas || !outTs || !outSnap) return false;
    for (uint32_t tries = 0u; tries < 8u; ++tries) {
        const uint32_t s1 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) continue;
        const bool has = __atomic_load_n(&c.hasSample, __ATOMIC_RELAXED) != 0u;
        const uint64_t ts = __atomic_load_n(&c.sampleNs, __ATOMIC_RELAXED);
        GarnetTelemetryV2 tmp {};
        tmp.valid_mask = __atomic_load_n(&c.validMask, __ATOMIC_RELAXED);
        tmp.device_util_pct = __atomic_load_n(&c.deviceUtilPct, __ATOMIC_RELAXED);
        tmp.gpu_activity_pct = __atomic_load_n(&c.gpuActivityPct, __ATOMIC_RELAXED);
        tmp.core_clock_mhz = __atomic_load_n(&c.coreClockMhz, __ATOMIC_RELAXED);
        tmp.mem_clock_mhz = __atomic_load_n(&c.memClockMhz, __ATOMIC_RELAXED);
        tmp.temp_c = __atomic_load_n(&c.tempC, __ATOMIC_RELAXED);
        tmp.total_power_w = __atomic_load_n(&c.totalPowerW, __ATOMIC_RELAXED);
        tmp.fan_rpm = __atomic_load_n(&c.fanRpm, __ATOMIC_RELAXED);
        tmp.fan_pct = __atomic_load_n(&c.fanPct, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            *outHas = has;
            *outTs = ts;
            *outSnap = tmp;
            return true;
        }
    }
    return false;
}

// Per-ring monotonic GPU time accounting state. Try-CAS busy guard avoids
// blocking or double-counting when EOP IRQs and wait/poll paths overlap.
struct RingAcctState {
    uint64_t accountedSeq { 0ull };
    uint64_t lastRetireNs { 0ull };
    uint32_t busy         { 0u };
};

inline void ring_acct_reset(RingAcctState &st, uint64_t seq = 0ull, uint64_t nowNs = 0ull) {
    __atomic_store_n(&st.accountedSeq, seq, __ATOMIC_RELEASE);
    __atomic_store_n(&st.lastRetireNs, nowNs, __ATOMIC_RELEASE);
    __atomic_store_n(&st.busy, 0u, __ATOMIC_RELEASE);
}

template <class CreditFn, class RetireSeqFn>
inline uint64_t account_retired_ring_traced(RingAcctState &st, const rdna4native::g2::OwnerLog &log,
                                            uint64_t retiredSeq, uint64_t nowNs,
                                            CreditFn &&creditFn, RetireSeqFn &&retireSeqFn) {
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&st.busy, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return 0ull;
    }

    uint64_t totalCredited = 0ull;
    const uint64_t prevSeq = st.accountedSeq;
    const uint64_t prevNs = st.lastRetireNs;
    if (retiredSeq > prevSeq) {
        const uint64_t endNs = (nowNs >= prevNs) ? nowNs : prevNs;
        uint64_t startSeq = prevSeq + 1ull;
        if (retiredSeq - prevSeq > static_cast<uint64_t>(rdna4native::g2::kOwnerN)) {
            startSeq = retiredSeq - static_cast<uint64_t>(rdna4native::g2::kOwnerN) + 1ull;
        }

        uint32_t validCount = 0u;
        uint64_t minSubmitNs = 0ull;
        bool haveMin = false;
        for (uint64_t seq = startSeq; seq <= retiredSeq; ++seq) {
            const rdna4native::g2::OwnerEnt &e = log.e[seq % rdna4native::g2::kOwnerN];
            if (e.seq != seq || e.slot >= rdna4native::g2::kMaxSessions || e.sessId == 0u) continue;
            if (e.submitNs != 0ull && (!haveMin || e.submitNs < minSubmitNs)) {
                minSubmitNs = e.submitNs;
                haveMin = true;
            }
            ++validCount;
        }

        if (validCount > 0u && haveMin) {
            const uint64_t batchStart = (minSubmitNs > prevNs) ? minSubmitNs : prevNs;
            const uint64_t totalNs = (endNs > batchStart) ? (endNs - batchStart) : 0ull;
            if (totalNs > 0ull) {
                const uint64_t share = totalNs / static_cast<uint64_t>(validCount);
                const uint64_t rem = totalNs % static_cast<uint64_t>(validCount);
                uint32_t seen = 0u;
                for (uint64_t seq = startSeq; seq <= retiredSeq; ++seq) {
                    const rdna4native::g2::OwnerEnt &e = log.e[seq % rdna4native::g2::kOwnerN];
                    if (e.seq != seq || e.slot >= rdna4native::g2::kMaxSessions || e.sessId == 0u) continue;
                    ++seen;
                    const uint64_t credit = share + (seen == validCount ? rem : 0ull);
                    if (credit > 0ull) creditFn(e.slot, e.sessId, credit);
                }
                totalCredited = totalNs;
            }
        }
        if (validCount > 0u) {
            for (uint64_t seq = startSeq; seq <= retiredSeq; ++seq) {
                const rdna4native::g2::OwnerEnt &e = log.e[seq % rdna4native::g2::kOwnerN];
                if (e.seq != seq || e.slot >= rdna4native::g2::kMaxSessions || e.sessId == 0u) continue;
                const uint64_t latNs = (e.submitNs != 0ull && endNs >= e.submitNs) ? (endNs - e.submitNs) : 0ull;
                retireSeqFn(seq, e.slot, e.sessId, latNs);
            }
        }

        st.accountedSeq = retiredSeq;
        st.lastRetireNs = endNs;
    }

    __atomic_store_n(&st.busy, 0u, __ATOMIC_RELEASE);
    return totalCredited;
}

template <class CreditFn>
inline uint64_t account_retired_ring(RingAcctState &st, const rdna4native::g2::OwnerLog &log,
                                     uint64_t retiredSeq, uint64_t nowNs, CreditFn &&creditFn) {
    return account_retired_ring_traced(
        st, log, retiredSeq, nowNs, creditFn,
        [](uint64_t, uint32_t, uint32_t, uint64_t) {});
}

constexpr uint64_t vcn_elapsed_ns(uint64_t submitNs, uint64_t retireNs) {
    return (submitNs != 0ull && retireNs > submitNs) ? (retireNs - submitNs) : 0ull;
}

// ---- Telemetry v3 (ABI 7): extended SMU sensors & largest contiguous VRAM free ----
struct SmuTelemetryV3Input {
    bool     layoutVerified  { false };
    bool     valuesPlausible { false };
    int32_t  hotspotTempC    { 0 };
    int32_t  vramTempC       { 0 };
    int32_t  vrTempC         { 0 };
    uint32_t socketPowerW    { 0u };
    uint32_t vcnActivityPct  { 0u };
    uint32_t uclkActivityPct { 0u };
    uint32_t fclkMhz         { 0u };
    uint32_t socclkMhz       { 0u };
    uint32_t dclkMhz         { 0u };
    uint32_t vclkMhz         { 0u };
    uint32_t pcieGen         { 0u };
    uint32_t pcieWidth       { 0u };
    uint32_t gfxVoltageMv    { 0u };
    uint32_t gfxCurrentMa    { 0u };
};

// Upstream Linux smu14_driver_if_v14_0.h declares uint16_t AvgCurrent[4] with no
// unit comment, smu_v14_0_2_ppt.c never reads it, and gpu_metrics_v1_3 has no
// current field. Because uint16_t cannot hold >65.5 A in 1 mA units on high-power
// Navi 48/44 rails and AverageSocketPower sums all rails rather than isolated
// VDD_GFX, keep raw AvgCurrent[] fail-closed to 0 mA so GARNET_TELEM3_GFX_CURRENT
// stays unset and SMCGarnetGPU omits IG{i}C.
// shortcut: SMU 14.0.2/14.0.3 AvgCurrent[] scaling awaits live silicon unit
// calibration via smu_log_metrics (see docs/decisions/telemetry-and-smc.md #3).
constexpr uint32_t decode_smu14_avg_current_ma(uint16_t rawAvgCurrent) {
    (void)rawAvgCurrent;
    return 0u;
}

inline bool decode_smu_sample_v3(const SmuTelemetryV3Input &in, GarnetTelemetryV3 *out) {
    if (!out) return false;
    *out = GarnetTelemetryV3 {};
    if (!in.layoutVerified || !in.valuesPlausible) return false;

    uint32_t mask = 0u;
    if (in.hotspotTempC != 0 &&
        in.hotspotTempC >= garnetthm::kMinPlausibleTempC &&
        in.hotspotTempC <= garnetthm::kMaxPlausibleTempC) {
        out->hotspot_temp_c = in.hotspotTempC;
        mask |= GARNET_TELEM3_HOTSPOT_TEMP;
    }
    if (in.vramTempC != 0 &&
        in.vramTempC >= garnetthm::kMinPlausibleTempC &&
        in.vramTempC <= garnetthm::kMaxPlausibleTempC) {
        out->vram_temp_c = in.vramTempC;
        mask |= GARNET_TELEM3_VRAM_TEMP;
    }
    if (in.vrTempC != 0 &&
        in.vrTempC >= garnetthm::kMinPlausibleTempC &&
        in.vrTempC <= garnetthm::kMaxPlausibleTempC) {
        out->vr_temp_c = in.vrTempC;
        mask |= GARNET_TELEM3_VR_TEMP;
    }
    if (in.socketPowerW > 0u && in.socketPowerW <= kMaxPlausiblePowerW) {
        out->socket_power_w = in.socketPowerW;
        mask |= GARNET_TELEM3_SOCKET_POWER;
    }
    if (in.vcnActivityPct <= 100u) {
        out->vcn_activity_pct = in.vcnActivityPct;
        mask |= GARNET_TELEM3_VCN_ACTIVITY;
    }
    if (in.uclkActivityPct <= 100u) {
        out->uclk_activity_pct = in.uclkActivityPct;
        mask |= GARNET_TELEM3_UCLK_ACTIVITY;
    }
    if (in.fclkMhz <= kMaxPlausibleClockMhz) {
        out->fclk_mhz = in.fclkMhz;
        mask |= GARNET_TELEM3_FCLK;
    }
    if (in.socclkMhz <= kMaxPlausibleClockMhz) {
        out->socclk_mhz = in.socclkMhz;
        mask |= GARNET_TELEM3_SOCCLK;
    }
    if (in.dclkMhz <= kMaxPlausibleClockMhz) {
        out->dclk_mhz = in.dclkMhz;
        mask |= GARNET_TELEM3_DCLK;
    }
    if (in.vclkMhz <= kMaxPlausibleClockMhz) {
        out->vclk_mhz = in.vclkMhz;
        mask |= GARNET_TELEM3_VCLK;
    }
    if (in.pcieGen >= 1u && in.pcieGen <= 6u && in.pcieWidth >= 1u && in.pcieWidth <= 16u) {
        out->pcie_gen = in.pcieGen;
        out->pcie_width = in.pcieWidth;
        mask |= GARNET_TELEM3_PCIE_LINK;
    }
    if (in.gfxVoltageMv >= kMinPlausibleGfxVoltMv && in.gfxVoltageMv <= kMaxPlausibleGfxVoltMv) {
        out->gfx_voltage_mv = in.gfxVoltageMv;
        mask |= GARNET_TELEM3_GFX_VOLTAGE;
    }
    if (in.gfxCurrentMa > 0u && in.gfxCurrentMa <= kMaxPlausibleGfxCurrMa) {
        out->gfx_current_ma = in.gfxCurrentMa;
        mask |= GARNET_TELEM3_GFX_CURRENT;
    }
    out->valid_mask = mask;
    return mask != 0u;
}

inline void apply_vram_largest_free(GarnetTelemetryV3 *out,
                                    bool vramKnown,
                                    uint64_t largestFreeBytes,
                                    uint64_t slabFreeBytes) {
    if (!out || !vramKnown) return;
    out->vram_largest_free_bytes = largestFreeBytes;
    out->slab_free_bytes = slabFreeBytes;
    out->valid_mask |= GARNET_TELEM3_VRAM_LARGEST_FREE;
}

struct TelemetryV3Cache {
    uint32_t seq             { 0u };
    uint8_t  hasSample       { 0u };
    uint32_t validMask       { 0u };
    int32_t  hotspotTempC    { 0 };
    int32_t  vramTempC       { 0 };
    int32_t  vrTempC         { 0 };
    uint32_t socketPowerW    { 0u };
    uint32_t vcnActivityPct  { 0u };
    uint32_t uclkActivityPct { 0u };
    uint32_t fclkMhz         { 0u };
    uint32_t socclkMhz       { 0u };
    uint32_t dclkMhz         { 0u };
    uint32_t vclkMhz         { 0u };
    uint32_t pcieGen         { 0u };
    uint32_t pcieWidth       { 0u };
    uint32_t gfxVoltageMv    { 0u };
    uint32_t gfxCurrentMa    { 0u };
};

inline void cache_write_v3(TelemetryV3Cache &c, const GarnetTelemetryV3 &s) {
    const uint32_t seq = __atomic_load_n(&c.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&c.seq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.validMask, s.valid_mask, __ATOMIC_RELAXED);
    __atomic_store_n(&c.hotspotTempC, s.hotspot_temp_c, __ATOMIC_RELAXED);
    __atomic_store_n(&c.vramTempC, s.vram_temp_c, __ATOMIC_RELAXED);
    __atomic_store_n(&c.vrTempC, s.vr_temp_c, __ATOMIC_RELAXED);
    __atomic_store_n(&c.socketPowerW, s.socket_power_w, __ATOMIC_RELAXED);
    __atomic_store_n(&c.vcnActivityPct, s.vcn_activity_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.uclkActivityPct, s.uclk_activity_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.fclkMhz, s.fclk_mhz, __ATOMIC_RELAXED);
    __atomic_store_n(&c.socclkMhz, s.socclk_mhz, __ATOMIC_RELAXED);
    __atomic_store_n(&c.dclkMhz, s.dclk_mhz, __ATOMIC_RELAXED);
    __atomic_store_n(&c.vclkMhz, s.vclk_mhz, __ATOMIC_RELAXED);
    __atomic_store_n(&c.pcieGen, s.pcie_gen, __ATOMIC_RELAXED);
    __atomic_store_n(&c.pcieWidth, s.pcie_width, __ATOMIC_RELAXED);
    __atomic_store_n(&c.gfxVoltageMv, s.gfx_voltage_mv, __ATOMIC_RELAXED);
    __atomic_store_n(&c.gfxCurrentMa, s.gfx_current_ma, __ATOMIC_RELAXED);
    __atomic_store_n(&c.hasSample, static_cast<uint8_t>(1u), __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.seq, seq + 2u, __ATOMIC_RELEASE);
}

inline bool cache_read_v3(const TelemetryV3Cache &c, bool *hasSampleOut, GarnetTelemetryV3 *out) {
    if (!out) return false;
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        const uint32_t s1 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        const bool has = __atomic_load_n(&c.hasSample, __ATOMIC_RELAXED) != 0u;
        GarnetTelemetryV3 tmp {};
        tmp.valid_mask        = __atomic_load_n(&c.validMask, __ATOMIC_RELAXED);
        tmp.hotspot_temp_c    = __atomic_load_n(&c.hotspotTempC, __ATOMIC_RELAXED);
        tmp.vram_temp_c       = __atomic_load_n(&c.vramTempC, __ATOMIC_RELAXED);
        tmp.vr_temp_c         = __atomic_load_n(&c.vrTempC, __ATOMIC_RELAXED);
        tmp.socket_power_w    = __atomic_load_n(&c.socketPowerW, __ATOMIC_RELAXED);
        tmp.vcn_activity_pct  = __atomic_load_n(&c.vcnActivityPct, __ATOMIC_RELAXED);
        tmp.uclk_activity_pct = __atomic_load_n(&c.uclkActivityPct, __ATOMIC_RELAXED);
        tmp.fclk_mhz          = __atomic_load_n(&c.fclkMhz, __ATOMIC_RELAXED);
        tmp.socclk_mhz        = __atomic_load_n(&c.socclkMhz, __ATOMIC_RELAXED);
        tmp.dclk_mhz          = __atomic_load_n(&c.dclkMhz, __ATOMIC_RELAXED);
        tmp.vclk_mhz          = __atomic_load_n(&c.vclkMhz, __ATOMIC_RELAXED);
        tmp.pcie_gen          = __atomic_load_n(&c.pcieGen, __ATOMIC_RELAXED);
        tmp.pcie_width        = __atomic_load_n(&c.pcieWidth, __ATOMIC_RELAXED);
        tmp.gfx_voltage_mv    = __atomic_load_n(&c.gfxVoltageMv, __ATOMIC_RELAXED);
        tmp.gfx_current_ma    = __atomic_load_n(&c.gfxCurrentMa, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            if (hasSampleOut) *hasSampleOut = has;
            *out = tmp;
            return true;
        }
    }
    if (hasSampleOut) *hasSampleOut = false;
    *out = GarnetTelemetryV3 {};
    return false;
}

} // namespace garnet_telem
