#include "amdgpu_smu.h"
#include <cstdio>
#include <cstring>
#include <vector>

static_assert(amdgpu::PPSMC::EnableSmuFeaturesLow == 0x08u, "EnableSmuFeaturesLow matches smu_v14_0_2_ppsmc.h");
static_assert(amdgpu::PPSMC::DisableSmuFeaturesLow == 0x0Au, "DisableSmuFeaturesLow matches smu_v14_0_2_ppsmc.h");
static_assert(amdgpu::PPSMC::GetRunningSmuFeaturesLow == 0x0Cu, "GetRunningSmuFeaturesLow matches smu_v14_0_2_ppsmc.h");
static_assert(amdgpu::PPSMC::SetWorkloadMask == 0x24u, "SetWorkloadMask matches smu_v14_0_2_ppsmc.h");

#ifndef kIOReturnNoResources
constexpr kern_return_t kIOReturnNoResources = static_cast<kern_return_t>(0xe00002beu);
#endif

namespace {
struct Message { uint32_t id, param; };
std::vector<Message> messages;
bool high_written;
bool reject_high;
bool reject_hardmin;
bool reject_softmin;
bool reject_enable;
bool bad_uclk_freq;
bool fine_uclk;
unsigned failures;
void expect(bool value, const char *description) {
    if (!value) { ++failures; std::printf("FAIL: %s\n", description); }
}
}

namespace amdgpu {
bool smu_lock_enter() { return true; }
void smu_lock_exit() {}
static kern_return_t uclk_wait_pending_reply(const DeviceContext &) { return kIOReturnSuccess; }
uint64_t smu_driver_table_mc(const DeviceContext &) { return 0; }
kern_return_t smu_get_driver_if_version(const DeviceContext &, uint32_t *value) {
    *value = 0x33;
    return kIOReturnSuccess;
}
kern_return_t smu_send_msg_with_param(const DeviceContext &, uint32_t id,
                                     uint32_t param, uint32_t *value) {
    messages.push_back({id, param});
    if (value) *value = 0;
    if (id == PPSMC::NotifyPowerSource && param != 0) return kIOReturnError;
    if (id == PPSMC::SetAllowedFeaturesMaskHigh) {
        if (reject_high) return kIOReturnUnsupported;
        high_written = true;
    }
    if (id == PPSMC::SetAllowedFeaturesMaskLow && !high_written)
        return kIOReturnNotReady;
    if (id == PPSMC::EnableAllSmuFeatures && reject_enable)
        return kIOReturnUnsupported;
    if (id == PPSMC::GetDpmFreqByIndex && value) {
        const uint32_t clk = param >> 16;
        const uint32_t idx = param & 0xFFFFu;
        if (clk == PPCLK::UCLK) {
            if (fine_uclk) {
                if (idx == 0xFFu) *value = 0x80000002u;
                else if (idx == 1u) *value = bad_uclk_freq ? 0u : 0x800004eau;
                else return kIOReturnError;
            } else {
                if (idx == 0xFFu) *value = 6u;
                else if (idx == 5u) *value = bad_uclk_freq ? 0u : 1258u;
                else return kIOReturnError;
            }
        } else {
            return kIOReturnError;
        }
    }
    if (id == PPSMC::SetHardMinByFreq && reject_hardmin)
        return kIOReturnUnsupported;
    if (id == PPSMC::SetSoftMinByFreq && reject_softmin)
        return kIOReturnUnsupported;
    return kIOReturnSuccess;
}
kern_return_t smu_send_msg(const DeviceContext &dev, uint32_t id) {
    return smu_send_msg_with_param(dev, id, 0, nullptr);
}
#define SMU_LOG(...) ((void)0)
#include "smu_setup_actual.inc"
#undef SMU_LOG
}

int main() {
    amdgpu::DeviceContext dev {};
    for (bool unsupported : {false, true}) {
        reject_high = unsupported;
        reject_hardmin = false;
        reject_enable = false;
        bad_uclk_freq = false;
        fine_uclk = unsupported;
        high_written = false;
        messages.clear();
        dev.smuDriverDramAddrMc = 0x8002e00000ull;
        expect(amdgpu::smu_smc_hw_setup(dev, 0x8002e00000) == kIOReturnSuccess,
               "setup completes with explicit feature-mask fallback");
        expect(dev.smuDriverDramAddrMc == 0ull,
               "smu_smc_hw_setup invalidates cached metrics DRAM address across setup");
        size_t hi = messages.size(), lo = messages.size();
        size_t enable_idx = messages.size(), gfx_max_idx = messages.size(), gfx_min_idx = messages.size();
        unsigned dram_hi = 0, dram_lo = 0, dc_btc = 0;
        unsigned ac = 0, enable = 0, hard_uclk = 0, hard_fclk = 0, gfx_unclamp_max = 0, gfx_unclamp_min = 0;
        for (size_t i = 0; i < messages.size(); ++i) {
            const auto &m = messages[i];
            if (m.id == amdgpu::PPSMC::SetDriverDramAddrHigh && m.param == 0x80u) ++dram_hi;
            if (m.id == amdgpu::PPSMC::SetDriverDramAddrLow && m.param == 0x02e00000u) ++dram_lo;
            if (m.id == amdgpu::PPSMC::RunDcBtc) ++dc_btc;
            if (m.id == amdgpu::PPSMC::NotifyPowerSource) {
                ++ac;
                expect(m.param == 0, "SMU 14 AC power source is zero, not DC");
            }
            if (m.id == amdgpu::PPSMC::SetAllowedFeaturesMaskHigh) hi = i;
            if (m.id == amdgpu::PPSMC::SetAllowedFeaturesMaskLow) lo = i;
            if (m.id == amdgpu::PPSMC::EnableAllSmuFeatures) { ++enable; enable_idx = i; }
            if (m.id == amdgpu::PPSMC::SetSoftMaxByFreq &&
                m.param == ((amdgpu::PPCLK::GFXCLK << 16) | 0xFFFFu)) {
                ++gfx_unclamp_max;
                gfx_max_idx = i;
            }
            if (m.id == amdgpu::PPSMC::SetSoftMinByFreq &&
                m.param == ((amdgpu::PPCLK::GFXCLK << 16) | 0u)) {
                ++gfx_unclamp_min;
                gfx_min_idx = i;
            }
            if (m.id == amdgpu::PPSMC::SetHardMinByFreq) {
                if (m.param == ((amdgpu::PPCLK::UCLK << 16) | 1258u)) ++hard_uclk;
                if ((m.param >> 16) == amdgpu::PPCLK::FCLK) ++hard_fclk;
            }
        }
        expect(dram_hi == 1 && dram_lo == 1 && dc_btc == 1,
               "driver DRAM address and RunDcBtc are sent during smc_hw_setup");
        expect(ac == 1 && enable == 1, "power source and master enable sent once");
        expect(hi < messages.size(), "high feature word is sent");
        if (unsupported)
            expect(lo == messages.size(), "high-word rejection does not send an invalid low-word commit");
        else
            expect(hi < lo && lo < messages.size(), "high feature word precedes low-word commit");
        expect(gfx_unclamp_max == 1 && gfx_unclamp_min == 1 &&
               enable_idx < gfx_max_idx && gfx_max_idx < gfx_min_idx,
               "smc_hw_setup unclamps GFXCLK (SoftMax=65535 then SoftMin=0) after EnableAllSmuFeatures");
        expect(hard_uclk == 1, "UCLK table pins top level (1258 MHz) via SetHardMinByFreq");
        expect(hard_fclk == 0, "FCLK is left unpinned so PMFW keeps low idle SOCCLK/power");
    }

    // Fallback to SetSoftMinByFreq when SetHardMinByFreq is rejected.
    reject_high = false; reject_hardmin = true; reject_enable = false; bad_uclk_freq = false; fine_uclk = false; high_written = false;
    messages.clear();
    expect(amdgpu::smu_smc_hw_setup(dev, 0x8002e00000) == kIOReturnSuccess, "soft-min fallback setup completes");
    unsigned soft_uclk = 0;
    for (const auto &m : messages)
        if (m.id == amdgpu::PPSMC::SetSoftMinByFreq && m.param == ((amdgpu::PPCLK::UCLK << 16) | 1258u)) ++soft_uclk;
    expect(soft_uclk == 1, "SetHardMin rejection falls back to SetSoftMinByFreq for UCLK");

    dev.smuOnline = true;
    uint32_t pinnedMhz = 0;
    expect(amdgpu::smu_pin_uclk_top(dev, &pinnedMhz) != kIOReturnSuccess && !pinnedMhz,
           "a rejected hard floor cannot authorize a modeset, even when a soft floor would succeed");
    reject_hardmin = false;
    reject_softmin = true;
    messages.clear();
    expect(amdgpu::smu_set_uclk_hard_min(dev, 0) != kIOReturnSuccess && messages.size() == 1 &&
           messages.front().id == amdgpu::PPSMC::SetSoftMinByFreq,
           "a failed soft-floor clear leaves the hard floor untouched");
    reject_softmin = false;
    expect(amdgpu::smu_pin_uclk_top(dev, &pinnedMhz) == kIOReturnSuccess && pinnedMhz == 1258u &&
           !amdgpu::smu_uclk_is_unpinned(dev),
           "a confirmed hard floor reports the queried top level and marks UCLK pinned");
    expect(amdgpu::smu_set_uclk_hard_min(dev, 0u) == kIOReturnSuccess &&
           amdgpu::smu_uclk_is_unpinned(dev),
           "smu_set_uclk_hard_min(0) marks UCLK unpinned");
    expect(amdgpu::smu_pin_uclk_top(dev, &pinnedMhz) == kIOReturnSuccess &&
           !amdgpu::smu_uclk_is_unpinned(dev),
           "smu_pin_uclk_top clears smuUclkUnpinned");
    expect(amdgpu::smu_set_uclk_hard_min(dev, 0u) == kIOReturnSuccess &&
           amdgpu::smu_uclk_is_unpinned(dev) &&
           amdgpu::smu_set_uclk_hard_min(dev, 1258u) == kIOReturnSuccess &&
           !amdgpu::smu_uclk_is_unpinned(dev),
           "non-zero smu_set_uclk_hard_min clears smuUclkUnpinned");

    // Out-of-range frequency is skipped safely without sending a bogus UCLK floor,
    // while boot GFXCLK soft-limit unclamp still runs unconditionally.
    reject_hardmin = false; bad_uclk_freq = true; high_written = false;
    messages.clear();
    expect(amdgpu::smu_smc_hw_setup(dev, 0x8002e00000) == kIOReturnSuccess, "bad UCLK frequency is non-fatal");
    unsigned any_uclk_pin = 0, boot_gfx_max = 0, boot_gfx_min = 0;
    for (const auto &m : messages) {
        if ((m.id == amdgpu::PPSMC::SetHardMinByFreq || m.id == amdgpu::PPSMC::SetSoftMinByFreq) &&
            (m.param >> 16) == amdgpu::PPCLK::UCLK) ++any_uclk_pin;
        if (m.id == amdgpu::PPSMC::SetSoftMaxByFreq &&
            m.param == ((amdgpu::PPCLK::GFXCLK << 16) | 0xFFFFu)) ++boot_gfx_max;
        if (m.id == amdgpu::PPSMC::SetSoftMinByFreq &&
            m.param == ((amdgpu::PPCLK::GFXCLK << 16) | 0u)) ++boot_gfx_min;
    }
    expect(any_uclk_pin == 0, "bad UCLK frequency skips UCLK pinning safely");
    expect(boot_gfx_max == 1 && boot_gfx_min == 1, "bad UCLK frequency still emits boot GFXCLK unclamp");

    // Failed EnableAllSmuFeatures skips DPM floor pinning, but STILL clears any
    // stale warm-reboot GFXCLK soft-max/soft-min clamp unconditionally.
    reject_enable = true; bad_uclk_freq = false; high_written = false;
    messages.clear();
    expect(amdgpu::smu_smc_hw_setup(dev, 0x8002e00000) == kIOReturnSuccess, "disabled DPM setup completes");
    unsigned any_dpm_query = 0;
    boot_gfx_max = 0; boot_gfx_min = 0;
    for (const auto &m : messages) {
        if (m.id == amdgpu::PPSMC::GetDpmFreqByIndex || m.id == amdgpu::PPSMC::SetHardMinByFreq) ++any_dpm_query;
        if (m.id == amdgpu::PPSMC::SetSoftMaxByFreq &&
            m.param == ((amdgpu::PPCLK::GFXCLK << 16) | 0xFFFFu)) ++boot_gfx_max;
        if (m.id == amdgpu::PPSMC::SetSoftMinByFreq &&
            m.param == ((amdgpu::PPCLK::GFXCLK << 16) | 0u)) ++boot_gfx_min;
    }
    expect(any_dpm_query == 0, "failed EnableAllSmuFeatures skips DPM clock pinning");
    expect(boot_gfx_max == 1 && boot_gfx_min == 1,
           "failed EnableAllSmuFeatures still emits unconditional GFXCLK unclamp");

    // Teardown / shutdown GFXCLK unclamp (stop / WillPowerOff / WillRestart / bringup_teardown):
    // clears any active idle-dpm Low clamp and synchronizes idleDpm state back to Auto.
    {
        amdgpu::DeviceContext tdDev {};
        amdgpu::SMUContext tdSmu {};
        tdDev.smuOnline = true;
        tdSmu.idleDpm.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, 0ull, 1000ull, 0ull);
        tdSmu.idleDpm.currentState = rdna4pwr::IdleDpmGovernor::kStateLow;
        tdSmu.idleDpm.lowProbePending = true;

        messages.clear();
        expect(amdgpu::smu_teardown_unclamp_gfxclk(tdDev, tdSmu) == kIOReturnSuccess,
               "teardown unclamp succeeds when SMU is live");
        expect(messages.size() == 2u &&
               messages[0].id == amdgpu::PPSMC::SetSoftMaxByFreq &&
               messages[0].param == ((amdgpu::PPCLK::GFXCLK << 16) | 0xFFFFu) &&
               messages[1].id == amdgpu::PPSMC::SetSoftMinByFreq &&
               messages[1].param == ((amdgpu::PPCLK::GFXCLK << 16) | 0u),
               "teardown unclamp emits SetSoftMaxByFreq(GFXCLK, 65535) then SetSoftMinByFreq(GFXCLK, 0)");
        expect(!tdSmu.idleDpm.is_low() && !tdSmu.idleDpm.lowProbePending,
               "teardown unclamp synchronizes idle-dpm governor state back to Auto");

        // Fail-closed guards: offline SMU, power-quarantined, sleeping, or unverified wake emit zero messages.
        messages.clear();
        tdDev.smuOnline = false;
        expect(amdgpu::smu_teardown_unclamp_gfxclk(tdDev, tdSmu) == kIOReturnNotReady,
               "teardown unclamp skips offline SMU");
        tdDev.smuOnline = true;
        tdDev.gfxoffPowerQuarantined = true;
        expect(amdgpu::smu_teardown_unclamp_gfxclk(tdDev, tdSmu) == kIOReturnNotReady,
               "teardown unclamp skips power-quarantined device");
        tdDev.gfxoffPowerQuarantined = false;
        tdSmu.sleepPending = true;
        expect(amdgpu::smu_teardown_unclamp_gfxclk(tdDev, tdSmu) == kIOReturnNotReady,
               "teardown unclamp skips sleepPending SMU");
        tdSmu.sleepPending = false;
        tdSmu.wakeUnverified = true;
        expect(amdgpu::smu_teardown_unclamp_gfxclk(tdDev, tdSmu) == kIOReturnNotReady,
               "teardown unclamp skips wakeUnverified SMU");
        expect(messages.empty(), "all guarded teardown unclamp rejections emit zero SMU traffic");
    }

    // SMU 14.0.2 vs 14.0.3 per-version verified IF range table.
    expect(!amdgpu::smu_driver_if_verified(0x2Du), "IF 0x2D is below verified range");
    expect(amdgpu::smu_driver_if_verified(0x2Eu), "IF 0x2E is verified");
    expect(amdgpu::smu_driver_if_verified(0x33u), "IF 0x33 (SMU 14.0.2) is verified");
    expect(!amdgpu::smu_driver_if_verified(0x34u), "SMU 14.0.2 IF 0x34 stays unverified");
    expect(amdgpu::smu_version_from_mp1(14u, 0u, 2u) == amdgpu::SmuVersion::V14_0_2 &&
           amdgpu::smu_version_from_mp1(14u, 0u, 3u) == amdgpu::SmuVersion::V14_0_3 &&
           amdgpu::smu_version_from_mp1(14u, 0u, 9u) == amdgpu::SmuVersion::Unknown,
           "smu_version_from_mp1 maps 14.0.2, 14.0.3, and unknown versions");
    expect(amdgpu::smu_driver_if_verified(0x2Eu, amdgpu::SmuVersion::V14_0_2) &&
           amdgpu::smu_driver_if_verified(0x33u, amdgpu::SmuVersion::V14_0_2) &&
           !amdgpu::smu_driver_if_verified(0x34u, amdgpu::SmuVersion::V14_0_2),
           "SMU 14.0.2 verifies 0x2E..0x33 and rejects 0x34");
    expect(amdgpu::smu_driver_if_verified(0x2Eu, amdgpu::SmuVersion::V14_0_3) &&
           amdgpu::smu_driver_if_verified(0x34u, amdgpu::SmuVersion::V14_0_3) &&
           amdgpu::smu_driver_if_verified(0x36u, amdgpu::SmuVersion::V14_0_3) &&
           !amdgpu::smu_driver_if_verified(0x37u, amdgpu::SmuVersion::V14_0_3),
           "SMU 14.0.3 (Navi 48 / R9700) verifies 0x2E..0x36 and rejects 0x37");
    expect(!amdgpu::smu_driver_if_verified(0x33u, amdgpu::SmuVersion::Unknown),
           "unknown SMU version fails closed on IF verification");

    // Active load (RX 9060 XT live 143 W FP32 snapshot: CurrClock stuck at 1000, PreDs 3088).
    amdgpu::SmuMetrics active {};
    active.CurrClock[amdgpu::SMUClk::GFXCLK] = 1000u;
    active.CurrClock[amdgpu::SMUClk::UCLK]   = 1258u;
    active.AverageGfxclkFrequencyTarget = 3130u;
    active.AverageGfxclkFrequencyPreDs  = 3088u;
    active.AverageGfxclkFrequencyPostDs = 2900u;
    active.AverageGfxActivity = 100u;
    active.AverageUclkActivity = 3u;
    active.AvgTemperature[amdgpu::SMUTemp::EDGE]    = 49u;
    active.AvgTemperature[amdgpu::SMUTemp::HOTSPOT] = 53u;
    expect(amdgpu::smu_effective_gfxclk_mhz(active) == 3088u,
           "active load selects AverageGfxclkFrequencyPreDs over static CurrClock 1000");
    expect(amdgpu::smu_metrics_plausible(active), "active RX 9060 XT metrics pass plausibility");

    // Low activity (<= 5%) selects PostDs (deep-sleep effective clock).
    amdgpu::SmuMetrics idle = active;
    idle.AverageGfxActivity = 5u;
    idle.AverageGfxclkFrequencyPostDs = 420u;
    expect(amdgpu::smu_effective_gfxclk_mhz(idle) == 420u,
           "low activity (<= 5%) selects AverageGfxclkFrequencyPostDs");
    idle.AverageGfxActivity = 6u;
    expect(amdgpu::smu_effective_gfxclk_mhz(idle) == 3088u,
           "activity > 5% switches back to AverageGfxclkFrequencyPreDs");

    // Fallbacks when primary average clock is 0.
    amdgpu::SmuMetrics fb = idle;
    fb.AverageGfxActivity = 0u;
    fb.AverageGfxclkFrequencyPostDs = 0u;
    expect(amdgpu::smu_effective_gfxclk_mhz(fb) == 3088u,
           "zero PostDs at idle falls back to PreDs");
    fb.AverageGfxclkFrequencyPreDs = 0u;
    expect(amdgpu::smu_effective_gfxclk_mhz(fb) == 1000u,
           "zero PreDs and PostDs falls back to CurrClock[GFXCLK]");

    // Effective VCN0 DCLK/VCLK prefer average frequency over DPG/deep-sleep CurrClock 25 MHz.
    amdgpu::SmuMetrics vcnClk = active;
    vcnClk.CurrClock[amdgpu::SMUClk::DCLK_0] = 25u;
    vcnClk.CurrClock[amdgpu::SMUClk::VCLK_0] = 25u;
    vcnClk.AverageDclk0Frequency = 1600u;
    vcnClk.AverageVclk0Frequency = 1920u;
    expect(amdgpu::smu_effective_dclk0_mhz(vcnClk) == 1600u &&
           amdgpu::smu_effective_vclk0_mhz(vcnClk) == 1920u,
           "VCN0 clock helpers prefer AverageDclk0/Vclk0Frequency over 25 MHz CurrClock");
    vcnClk.AverageDclk0Frequency = 0u;
    vcnClk.AverageVclk0Frequency = 0u;
    vcnClk.MovingAverageDclk0Frequency = 1400u;
    vcnClk.MovingAverageVclk0Frequency = 1700u;
    expect(amdgpu::smu_effective_dclk0_mhz(vcnClk) == 1400u &&
           amdgpu::smu_effective_vclk0_mhz(vcnClk) == 1700u,
           "VCN0 clock helpers fall back to MovingAverage when Average is 0");
    vcnClk.MovingAverageDclk0Frequency = 0u;
    vcnClk.MovingAverageVclk0Frequency = 0u;
    expect(amdgpu::smu_effective_dclk0_mhz(vcnClk) == 25u &&
           amdgpu::smu_effective_vclk0_mhz(vcnClk) == 25u,
           "VCN0 clock helpers fall back to CurrClock when averages are 0");

    // Plausibility rejects corrupted/shifted fields.
    amdgpu::SmuMetrics badClk = active;
    badClk.AverageGfxclkFrequencyPreDs = 5500u;
    expect(!amdgpu::smu_metrics_plausible(badClk), "out-of-range effective GFXCLK fails plausibility");
    amdgpu::SmuMetrics badTemp = active;
    badTemp.AvgTemperature[amdgpu::SMUTemp::HOTSPOT] = 40u;
    expect(!amdgpu::smu_metrics_plausible(badTemp), "hotspot < edge fails plausibility");
    amdgpu::SmuMetrics badAct = active;
    badAct.AverageGfxActivity = 101u;
    expect(!amdgpu::smu_metrics_plausible(badAct), "activity > 100% fails plausibility");

    uint8_t navi48Metrics[260] = {};
    navi48Metrics[8] = 0xe2;
    navi48Metrics[9] = 0x04;
    navi48Metrics[46] = 0x8c;
    navi48Metrics[47] = 0x0a;
    navi48Metrics[124] = 96;
    navi48Metrics[140] = 64;
    navi48Metrics[142] = 87;
    amdgpu::SmuMetrics decoded {};
    std::memcpy(&decoded, navi48Metrics, sizeof(decoded));
    expect(amdgpu::smu_driver_if_verified(0x32) && amdgpu::smu_driver_if_verified(0x33) &&
           amdgpu::smu_metrics_plausible(decoded) &&
           amdgpu::smu_effective_gfxclk_mhz(decoded) == 2700 &&
           decoded.AvgTemperature[amdgpu::SMUTemp::HOTSPOT] == 87,
           "SMU 14.0.3 IF 0x32/0x33 decodes the active clock and temperature fields");
    expect(amdgpu::PPSMC::PowerUpVcn == 0x2Au && amdgpu::PPSMC::PowerDownVcn == 0x2Bu &&
           amdgpu::PPSMC::SetWorkloadMask == 0x24u && amdgpu::PPSMC::AllowGfxOff == 0x28u &&
           amdgpu::PPSMC::DisallowGfxOff == 0x29u,
           "SMU 14.0.2/14.0.3 share identical VCN power-gate, workload, and GfxOff PPSMC IDs");
    navi48Metrics[142] = 126;
    std::memcpy(&decoded, navi48Metrics, sizeof(decoded));
    expect(!amdgpu::smu_metrics_plausible(decoded), "SMU 14.0.3 rejects an out-of-range hotspot");

    std::printf("smu setup: %u failed; simulated PMFW, no hardware access\n", failures);
    return failures ? 1 : 0;
}
