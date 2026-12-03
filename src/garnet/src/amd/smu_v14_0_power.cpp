// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMU 14.0.x power management extensions: refcounted GFXOFF guard with
// delayed-idle hysteresis, sleep/wake quarantine events, activity-driven
// GFXCLK idle-DPM governor, power states, and PMFW metrics decoding.

#include "amdgpu_smu.h"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOReturn.h>
#include <kern/clock.h>

#ifdef KERNEL
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#endif

#include "amdgpu_log.h"

namespace amdgpu {

namespace {

uint64_t power_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

// ---- Active GFXOFF guard state ----
const DeviceContext *gGfxOffDev      = nullptr;
SMUContext          *gGfxOffSmu      = nullptr;
GfxOffTelemetryFn    gGfxOffTelemFn  = nullptr;
void                *gGfxOffTelemCtx = nullptr;

struct GfxOffNotify {
    GfxOffTelemetryFn fn  = nullptr;
    void             *ctx = nullptr;
    GfxOffTelemetry   snap {};
};

GfxOffTelemetry gfxoff_make_telemetry_locked(const SMUContext &smu) {
    GfxOffTelemetry t {};
    t.hwEnabled      = smu.gfxoff.hw_enabled;
    t.hwDisallowed   = smu.gfxoff.hw_disallowed;
    t.faulted        = smu.gfxoff.faulted;
    t.lateDisabled   = smu.gfxoff.late_disabled;
    t.disallowOps    = smu.gfxoff.disallow_ops;
    t.allowOps       = smu.gfxoff.allow_ops;
    t.lateAllowCount = smu.gfxoff.late_allow_count;
    t.maxAllowUs     = smu.gfxoff.max_allow_us;
    t.disabledReason = smu.gfxoff.disabled_reason();
    return t;
}

void gfxoff_stage_notify_locked(const SMUContext &smu, GfxOffNotify *out) {
    if (!out || !gGfxOffTelemFn) return;
    out->fn   = gGfxOffTelemFn;
    out->ctx  = gGfxOffTelemCtx;
    out->snap = gfxoff_make_telemetry_locked(smu);
}

void gfxoff_flush_notify(const GfxOffNotify &n) {
    if (n.fn) n.fn(n.ctx, n.snap);
}

void gfxoff_cancel_idle_timer_locked();

kern_return_t gfxoff_send_allow_locked(const DeviceContext &dev, SMUContext &smu, GfxOffNotify *notify) {
    const uint64_t t0Ns = power_now_ns();
    const kern_return_t kr = smu_send_msg(dev, PPSMC::AllowGfxOff);
    const uint64_t t1Ns = power_now_ns();
    const uint64_t elapsedUs = (t1Ns >= t0Ns) ? ((t1Ns - t0Ns) / 1000ull) : 0ull;

    smu.gfxoff.commit(rdna4gfxoff::Action::SendAllow, kr == kIOReturnSuccess);

    const uint32_t prevLate        = smu.gfxoff.late_allow_count;
    const bool     wasLateDisabled = smu.gfxoff.late_disabled;
    const rdna4gfxoff::Action breakerAct = smu.gfxoff.note_allow_latency_us(elapsedUs);
    if (breakerAct == rdna4gfxoff::Action::SendDisallow) {
        if (!wasLateDisabled) {
            SMU_LOG("gfxoff: disabling for this boot after %u slow AllowGfxOff replies (>%llu us, max=%llu us)",
                    smu.gfxoff.late_allow_count,
                    static_cast<unsigned long long>(rdna4gfxoff::kGfxOffLateThreshUs),
                    static_cast<unsigned long long>(smu.gfxoff.max_allow_us));
        }
        gfxoff_cancel_idle_timer_locked();
        if (dev.smuOnline) {
            const kern_return_t dkr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
            smu.gfxoff.finish_disable(dkr == kIOReturnSuccess);
        } else {
            smu.gfxoff.finish_disable(false);
        }
    }
    if (smu.gfxoff.late_allow_count != prevLate || smu.gfxoff.late_disabled != wasLateDisabled) {
        gfxoff_stage_notify_locked(smu, notify);
    }
    return kr;
}

#ifdef KERNEL
IOWorkLoop         *gGfxOffWL    = nullptr;
IOTimerEventSource *gGfxOffTimer = nullptr;

void gfxoff_idle_timer_cb(OSObject *, IOTimerEventSource *) {
    GfxOffNotify notify {};
    {
        SmuSeq seq;
        if (!seq.held) return;
        if (!gGfxOffDev || !gGfxOffSmu) return;
        if (!gGfxOffDev->smuOnline || gGfxOffDev->graphicsPowerQuarantined() ||
            gGfxOffSmu->sleepPending || gGfxOffSmu->wakeUnverified) {
            gGfxOffSmu->gfxoff.pending_allow = false;
            return;
        }
        const rdna4gfxoff::Action act =
            gGfxOffSmu->gfxoff.on_idle_timer(gGfxOffDev->smuOnline, power_now_ns());
        if (act == rdna4gfxoff::Action::SendAllow) {
            (void)gfxoff_send_allow_locked(*gGfxOffDev, *gGfxOffSmu, &notify);
        }
    }
    gfxoff_flush_notify(notify);
}

void gfxoff_schedule_idle_timer_locked() {
    if (!gGfxOffTimer) return;
    (void)gGfxOffTimer->setTimeoutMS(rdna4gfxoff::kGfxOffIdleDelayMs);
}

void gfxoff_cancel_idle_timer_locked() {
    if (gGfxOffTimer) gGfxOffTimer->cancelTimeout();
}

void gfxoff_setup_timer() {
    if (gGfxOffWL) return;
    gGfxOffWL = IOWorkLoop::workLoop();
    if (!gGfxOffWL) return;
    gGfxOffTimer = IOTimerEventSource::timerEventSource(gGfxOffWL, &gfxoff_idle_timer_cb);
    if (!gGfxOffTimer || gGfxOffWL->addEventSource(gGfxOffTimer) != kIOReturnSuccess) {
        if (gGfxOffTimer) { gGfxOffTimer->release(); gGfxOffTimer = nullptr; }
        gGfxOffWL->release();
        gGfxOffWL = nullptr;
    }
}

void gfxoff_destroy_timer() {
    if (gGfxOffTimer && gGfxOffWL) {
        gGfxOffTimer->cancelTimeout();
        gGfxOffWL->removeEventSource(gGfxOffTimer);
    }
    if (gGfxOffTimer) { gGfxOffTimer->release(); gGfxOffTimer = nullptr; }
    if (gGfxOffWL)    { gGfxOffWL->release();    gGfxOffWL    = nullptr; }
}
#else
void gfxoff_schedule_idle_timer_locked() {}
void gfxoff_cancel_idle_timer_locked() {}
void gfxoff_setup_timer() {}
void gfxoff_destroy_timer() {}
#endif

// ---- Activity-driven GFXCLK Idle-DPM governor state ----
DeviceContext *gIdleDev       = nullptr;
SMUContext    *gIdleSmu       = nullptr;
IdleDpmBusyFn  gIdleHwBusyFn  = nullptr;
void          *gIdleHwBusyCtx = nullptr;

volatile uint32_t gIdleIsLow         = 0u;
volatile uint32_t gIdleLightSubmits  = 0u;
volatile uint32_t gIdleHeavyPending  = 0u;
volatile uint64_t gIdleLastActNs     = 0ull;

void idle_publish_low(const SMUContext *smu) {
    const uint32_t isLow = (smu && smu->idleDpm.is_low()) ? 1u : 0u;
    __atomic_store_n(&gIdleIsLow, isLow, __ATOMIC_RELEASE);
}

#ifdef KERNEL
constexpr uint32_t kIdlePollMs       = 250u;
constexpr uint32_t kIdleKickMs       = 5u;

IOWorkLoop         *gIdleWL    = nullptr;
IOTimerEventSource *gIdleTimer = nullptr;

void idle_dpm_apply_action_locked(rdna4pwr::IdleDpmAction act) {
    if (!gIdleDev || !gIdleSmu) return;
    if (!gIdleDev->smuOnline || gIdleDev->graphicsPowerQuarantined() ||
        gIdleSmu->sleepPending || gIdleSmu->wakeUnverified) {
        return;
    }
    if (act == rdna4pwr::IdleDpmAction::SetAuto) {
        const kern_return_t kr = smu_set_power_state(*gIdleDev, SMUPowerState::Auto);
        gIdleSmu->idleDpm.commit(act, kr == kIOReturnSuccess);
        idle_publish_low(gIdleSmu);
    } else if (act == rdna4pwr::IdleDpmAction::SetLow) {
        const kern_return_t kr = smu_set_power_state(*gIdleDev, SMUPowerState::Low);
        gIdleSmu->idleDpm.commit(act, kr == kIOReturnSuccess);
        idle_publish_low(gIdleSmu);
    }
}

void idle_dpm_timer_cb(OSObject *, IOTimerEventSource *sender) {
    const uint64_t nowNs = power_now_ns();
    compute_power_tick(nowNs);

    uint32_t nextMs = kIdlePollMs;
    {
        SmuSeq seq;
        if (seq.held && gIdleDev && gIdleSmu) {
            const bool hwBusy = (gIdleHwBusyFn != nullptr) && gIdleHwBusyFn(gIdleHwBusyCtx);
            const uint32_t heavy = __atomic_exchange_n(&gIdleHeavyPending, 0u, __ATOMIC_ACQ_REL);
            const uint32_t light = __atomic_exchange_n(&gIdleLightSubmits, 0u, __ATOMIC_ACQ_REL);

            if (heavy != 0u) {
                const auto act = gIdleSmu->idleDpm.on_activity(nowNs);
                idle_dpm_apply_action_locked(act);
            } else if (gIdleSmu->idleDpm.is_low() && light > 0u) {
                uint32_t probeMs = 0u;
                bool resetWin = false;
                const auto act = gIdleSmu->idleDpm.on_low_probe(
                    nowNs, hwBusy, light, &probeMs, &resetWin);
                idle_dpm_apply_action_locked(act);
                if (probeMs != 0u) nextMs = probeMs;
            } else {
                const auto act = gIdleSmu->idleDpm.on_tick(nowNs, hwBusy, light);
                idle_dpm_apply_action_locked(act);
            }
        }
    }

    if (sender && gIdleDev && gIdleSmu) {
        if (compute_power_needs_immediate_tick()) {
            (void)sender->setTimeoutMS(kIdleKickMs);
        } else {
            (void)sender->setTimeoutMS(nextMs);
        }
    }
}
#endif

} // namespace

// ---- Power state, DPM queries, workload mask, metrics ----

bool smu_query_dpm_max_mhz(const DeviceContext &dev, uint32_t clk, uint32_t *outMhz) {
    if (outMhz) *outMhz = 0u;
    if (!dev.smuOnline) return false;

    SmuSeq seq;
    if (!seq.held) return false;

    uint32_t rawCount = 0u;
    if (smu_send_msg_with_param(dev, PPSMC::GetDpmFreqByIndex,
                                (clk << 16) | 0xFFu, &rawCount) != kIOReturnSuccess) {
        return false;
    }
    const bool fine = (rawCount & 0x80000000u) != 0u;
    const uint32_t count = fine ? 2u : (rawCount & 0xFFu);
    if (count == 0u || count > 16u) return false;

    uint32_t rawFreq = 0u;
    if (smu_send_msg_with_param(dev, PPSMC::GetDpmFreqByIndex,
                                (clk << 16) | (count - 1u), &rawFreq) != kIOReturnSuccess) {
        return false;
    }
    const uint32_t mhz = rawFreq & 0xFFFFu;
    if (mhz == 0u || mhz > 5000u) return false;
    if (outMhz) *outMhz = mhz;
    return true;
}

kern_return_t smu_set_power_state(const DeviceContext &dev, uint32_t state) {
    if (!dev.smuOnline) return kIOReturnNotReady;
    if (state > SMUPowerState::Peak) return kIOReturnBadArgument;

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    switch (state) {
    case SMUPowerState::Auto: {
        const kern_return_t r1 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, (PPCLK::GFXCLK << 16) | 0xFFFFu, nullptr);
        const kern_return_t r2 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, (PPCLK::GFXCLK << 16) | 0u, nullptr);
        return (r1 != kIOReturnSuccess) ? r1 : r2;
    }
    case SMUPowerState::Low: {
        const kern_return_t r1 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, (PPCLK::GFXCLK << 16) | 0u, nullptr);
        const kern_return_t r2 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, (PPCLK::GFXCLK << 16) | 200u, nullptr);
        return (r1 != kIOReturnSuccess) ? r1 : r2;
    }
    case SMUPowerState::Mid: {
        const kern_return_t r1 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, (PPCLK::GFXCLK << 16) | 0u, nullptr);
        const kern_return_t r2 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, (PPCLK::GFXCLK << 16) | 1500u, nullptr);
        return (r1 != kIOReturnSuccess) ? r1 : r2;
    }
    case SMUPowerState::High: {
        const kern_return_t r1 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, (PPCLK::GFXCLK << 16) | 0u, nullptr);
        const kern_return_t r2 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, (PPCLK::GFXCLK << 16) | 2400u, nullptr);
        return (r1 != kIOReturnSuccess) ? r1 : r2;
    }
    case SMUPowerState::Peak: {
        uint32_t maxMhz = 0u;
        const bool haveMax = smu_query_dpm_max_mhz(dev, PPCLK::GFXCLK, &maxMhz);
        const kern_return_t r1 = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, (PPCLK::GFXCLK << 16) | 0xFFFFu, nullptr);
        if (r1 != kIOReturnSuccess) return r1;
        if (haveMax && maxMhz >= 100u && maxMhz <= 5000u) {
            return smu_send_msg_with_param(
                dev, PPSMC::SetSoftMinByFreq, (PPCLK::GFXCLK << 16) | maxMhz, nullptr);
        }
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnBadArgument;
    }
}

kern_return_t smu_set_soft_freq_range(const DeviceContext &dev, uint32_t clk,
                                      uint32_t minMhz, uint32_t maxMhz) {
    if (!dev.smuOnline) return kIOReturnNotReady;
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    if (maxMhz != 0u) {
        const kern_return_t rMax = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, (clk << 16) | (maxMhz & 0xFFFFu), nullptr);
        if (rMax != kIOReturnSuccess) return rMax;
    }
    return smu_send_msg_with_param(
        dev, PPSMC::SetSoftMinByFreq, (clk << 16) | (minMhz & 0xFFFFu), nullptr);
}

kern_return_t smu_set_workload_mask(const DeviceContext &dev, uint32_t mask) {
    return compute_power_send_video_mask(dev, mask);
}

kern_return_t smu_set_external_client_df_cstate_allow(const DeviceContext &dev, bool allow) {
    if (!dev.smuOnline) return kIOReturnNotReady;
    return smu_send_msg_with_param(dev, PPSMC::SetExternalClientDfCstateAllow,
                                   allow ? 1u : 0u, nullptr);
}

kern_return_t smu_read_metrics(const DeviceContext &dev, SmuMetricsResult *out) {
    if (!out) return kIOReturnBadArgument;
    *out = SmuMetricsResult {};
    if (!dev.smuOnline) return kIOReturnNotReady;

    size_t tblSize = 0u;
    void *cpu = smu_driver_table_cpu(dev, &tblSize);
    const uint64_t mc = smu_driver_table_mc(dev);
    if (!cpu || mc == 0ull || tblSize < sizeof(SmuMetrics)) {
        return kIOReturnNotReady;
    }

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    uint32_t ifVer = dev.smuDriverIfVersion;
    if (ifVer == 0u) {
        (void)smu_get_driver_if_version(dev, &ifVer);
    }
    const SmuVersion smuVer = smu_version_from_device(dev);
    out->if_version      = ifVer;
    out->layout_verified = smu_driver_if_verified(
        ifVer, (smuVer == SmuVersion::Unknown) ? SmuVersion::V14_0_2 : smuVer);

    const kern_return_t hiKr = smu_send_msg_with_param(
        dev, PPSMC::SetDriverDramAddrHigh, static_cast<uint32_t>(mc >> 32), nullptr);
    if (hiKr != kIOReturnSuccess) return hiKr;
    const kern_return_t loKr = smu_send_msg_with_param(
        dev, PPSMC::SetDriverDramAddrLow, static_cast<uint32_t>(mc & 0xFFFFFFFFull), nullptr);
    if (loKr != kIOReturnSuccess) return loKr;

    const kern_return_t trKr = smu_send_msg_with_param(
        dev, PPSMC::TransferTableSmu2Dram, SMUTable::SMU_METRICS, nullptr);
    if (trKr != kIOReturnSuccess) return trKr;

    memcpy(&out->metrics, cpu, sizeof(SmuMetrics));
    out->values_plausible = smu_metrics_plausible(out->metrics);
    return kIOReturnSuccess;
}

void smu_log_metrics(const SmuMetricsResult &res) {
    const SmuMetrics &m = res.metrics;
    SMU_LOG("metrics: if=0x%x verified=%u plausible=%u gfx=%u MHz uclk=%u MHz "
            "edge=%u C hot=%u C mem=%u C pwr=%u/%u W act=%u%%",
            res.if_version, res.layout_verified ? 1u : 0u, res.values_plausible ? 1u : 0u,
            smu_effective_gfxclk_mhz(m), m.CurrClock[SMUClk::UCLK],
            m.AvgTemperature[SMUTemp::EDGE], m.AvgTemperature[SMUTemp::HOTSPOT],
            m.AvgTemperature[SMUTemp::MEM],
            m.AverageSocketPower, m.AverageTotalBoardPower, m.AverageGfxActivity);
}

// ---- GFXOFF refcounted guard & power-event lifecycle ----

kern_return_t gfx_off_boot_init(const DeviceContext &dev, SMUContext &smu,
                                bool bootArgPresent, uint32_t bootArgValue,
                                bool *outArmed) {
    if (outArmed) *outArmed = false;

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    // Preserve boot-lifetime slow-AllowGfxOff breaker latch across S3 re-init.
    const bool     wasLateDisabled = smu.gfxoff.late_disabled;
    const uint32_t prevLateCount   = smu.gfxoff.late_allow_count;
    const uint64_t prevMaxUs       = smu.gfxoff.max_allow_us;

    smu.gfxoff.configure(bootArgPresent, bootArgValue, /*hysteresis=*/true);
    smu.gfxoff.late_disabled    = wasLateDisabled;
    smu.gfxoff.late_allow_count = prevLateCount;
    smu.gfxoff.max_allow_us     = prevMaxUs;
    smu.sleepPending     = false;
    smu.wakeUnverified   = false;
    smu.shutdownSeen     = false;
    smu.displayWakePhase = 0u;
    smu.displayWakeDev   = nullptr;

    gGfxOffDev = &dev;
    gGfxOffSmu = &smu;

    if (rdna4gfxoff::gfxoff_hw_opt_in(bootArgPresent, bootArgValue)) {
        gfxoff_setup_timer();
        const bool armed = smu.gfxoff.arm_while_awake();
        if (armed && dev.smuOnline) {
            smu.gfxoff.pending_allow  = true;
            smu.gfxoff.idle_timer_arms++;
            smu.gfxoff.allow_deadline =
                power_now_ns() + static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ull;
            gfxoff_schedule_idle_timer_locked();
        }
        if (outArmed) *outArmed = armed;
    }
    return kIOReturnSuccess;
}

kern_return_t gfx_off_ctrl(const DeviceContext &dev, SMUContext &smu, bool allow) {
    GfxOffNotify notify {};
    kern_return_t ret = kIOReturnInternalError;
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;

        if (!allow) {
            if (dev.graphicsPowerQuarantined() || smu.sleepPending || smu.wakeUnverified) {
                return kIOReturnNotReady;
            }
        }

        const bool wasFaulted = smu.gfxoff.faulted;
        const rdna4gfxoff::Action act = smu.gfxoff.request(allow, dev.smuOnline);
        switch (act) {
        case rdna4gfxoff::Action::None:
            if (!allow) gfxoff_cancel_idle_timer_locked();
            ret = kIOReturnSuccess;
            break;

        case rdna4gfxoff::Action::Underflow:
            ret = kIOReturnBadArgument;
            break;

        case rdna4gfxoff::Action::Faulted:
            if (!wasFaulted && smu.gfxoff.faulted) {
                gfxoff_stage_notify_locked(smu, &notify);
            }
            ret = kIOReturnNotReady;
            break;

        case rdna4gfxoff::Action::ScheduleAllow:
            smu.gfxoff.allow_deadline =
                power_now_ns() + static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ull;
            gfxoff_schedule_idle_timer_locked();
            ret = kIOReturnSuccess;
            break;

        case rdna4gfxoff::Action::SendDisallow: {
            gfxoff_cancel_idle_timer_locked();
            const kern_return_t kr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
            smu.gfxoff.commit(act, kr == kIOReturnSuccess);
            if (!wasFaulted && smu.gfxoff.faulted) {
                gfxoff_stage_notify_locked(smu, &notify);
            }
            ret = kr;
            break;
        }

        case rdna4gfxoff::Action::SendAllow:
            ret = gfxoff_send_allow_locked(dev, smu, &notify);
            break;
        }
    }
    gfxoff_flush_notify(notify);
    return ret;
}

kern_return_t gfx_off_teardown(const DeviceContext &dev, SMUContext &smu) {
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    gfxoff_cancel_idle_timer_locked();

    if (smu.wakeUnverified) {
        return kIOReturnNotReady;
    }

    const rdna4gfxoff::Action act = smu.gfxoff.disable_hw();
    if (act == rdna4gfxoff::Action::SendDisallow) {
        if (!dev.smuOnline) {
            smu.gfxoff.finish_disable(false);
            return kIOReturnNotReady;
        }
        const kern_return_t kr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
        if (kr != kIOReturnSuccess) {
            return kr;
        }
        smu.gfxoff.finish_disable(true);
    }

    if (gGfxOffSmu == &smu) {
        gGfxOffDev = nullptr;
        gGfxOffSmu = nullptr;
    }
    gfxoff_destroy_timer();
    return kIOReturnSuccess;
}

kern_return_t gfx_off_power_event(DeviceContext &dev, SMUContext &smu, GfxOffPowerEvent ev) {
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    switch (ev) {
    case GfxOffPowerEvent::WillSleep: {
        compute_power_stop(/*detach=*/false);
        gfxoff_cancel_idle_timer_locked();
        const rdna4gfxoff::Action act = smu.gfxoff.disable_hw();
        kern_return_t kr = kIOReturnSuccess;
        if (act == rdna4gfxoff::Action::SendDisallow && dev.smuOnline) {
            kr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
            smu.gfxoff.finish_disable(kr == kIOReturnSuccess);
        }
        smu.sleepPending           = true;
        dev.gfxoffPowerQuarantined = true;
        smu.displayWakePhase       = smu.shutdownSeen ? 0u : 1u;
        smu.displayWakeDev         = smu.shutdownSeen ? nullptr : &dev;
        return kr;
    }

    case GfxOffPowerEvent::WillNotSleep: {
        if (smu.wakeUnverified || smu.shutdownSeen) {
            return kIOReturnNotReady;
        }
        if (smu.sleepPending) {
            smu.sleepPending           = false;
            dev.gfxoffPowerQuarantined = false;
            smu.gfxoff.hw_enabled      = false;
            smu.gfxoff.pending_allow   = false;
            smu.displayWakePhase       = 0u;
            smu.displayWakeDev         = nullptr;
        }
        return kIOReturnSuccess;
    }

    case GfxOffPowerEvent::WillPowerOn: {
        smu.wakeUnverified         = true;
        dev.gfxoffPowerQuarantined = true;
        if (!smu.shutdownSeen && smu.displayWakeDev == &dev &&
            (smu.displayWakePhase == 1u || smu.displayWakePhase == 2u)) {
            smu.displayWakePhase = 2u;
        } else {
            smu.displayWakePhase = 0u;
            smu.displayWakeDev   = nullptr;
        }
        return kIOReturnSuccess;
    }

    case GfxOffPowerEvent::HasPoweredOn: {
        smu.wakeUnverified         = true;
        dev.gfxoffPowerQuarantined = true;
        if (!smu.shutdownSeen && smu.displayWakeDev == &dev &&
            (smu.displayWakePhase == 2u || smu.displayWakePhase == 3u)) {
            smu.displayWakePhase = 3u;
        } else {
            smu.displayWakePhase = 0u;
            smu.displayWakeDev   = nullptr;
        }
        return kIOReturnSuccess;
    }

    case GfxOffPowerEvent::Shutdown: {
        compute_power_stop(/*detach=*/false);
        gfxoff_cancel_idle_timer_locked();
        const rdna4gfxoff::Action act = smu.gfxoff.disable_hw();
        if (act == rdna4gfxoff::Action::SendDisallow && dev.smuOnline && !smu.wakeUnverified) {
            const kern_return_t kr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
            smu.gfxoff.finish_disable(kr == kIOReturnSuccess);
        }
        smu.shutdownSeen           = true;
        smu.sleepPending           = true;
        smu.wakeUnverified         = true;
        dev.gfxoffPowerQuarantined = true;
        smu.displayWakePhase       = 0u;
        smu.displayWakeDev         = nullptr;
        return kIOReturnSuccess;
    }
    }
    return kIOReturnBadArgument;
}

void gfx_off_s3_reset(DeviceContext &dev, SMUContext &smu) {
    SmuSeq seq;
    if (!seq.held) return;
    smu.sleepPending           = false;
    smu.wakeUnverified         = false;
    smu.shutdownSeen           = false;
    smu.displayWakePhase       = 0u;
    smu.displayWakeDev         = nullptr;
    dev.gfxoffPowerQuarantined = false;
    compute_power_on_resume();
}

void gfx_off_set_telemetry_cb(GfxOffTelemetryFn fn, void *ctx) {
    SmuSeq seq;
    if (!seq.held) return;
    gGfxOffTelemFn  = fn;
    gGfxOffTelemCtx = ctx;
}

bool gfx_off_telemetry_snapshot(const SMUContext &smu, GfxOffTelemetry *out) {
    if (!out) return false;
    SmuSeq seq;
    if (!seq.held) return false;
    *out = gfxoff_make_telemetry_locked(smu);
    return true;
}

SMUContext *gfx_off_active_context() {
    return gGfxOffSmu;
}

ScopedGfxOffGuard::ScopedGfxOffGuard(const DeviceContext &dev, bool active)
    : dev_(active ? &dev : nullptr) {
    if (!active) return;
    SMUContext *smu = gGfxOffSmu;
    if (!smu || gGfxOffDev != &dev) {
        if (dev.graphicsPowerQuarantined()) {
            status_ = kIOReturnNotReady;
        }
        return;
    }
    status_ = gfx_off_ctrl(dev, *smu, /*allow=*/false);
    acquired_ = (status_ == kIOReturnSuccess);
}

ScopedGfxOffGuard::~ScopedGfxOffGuard() {
    if (acquired_ && dev_ && gGfxOffSmu && gGfxOffDev == dev_) {
        (void)gfx_off_ctrl(*dev_, *gGfxOffSmu, /*allow=*/true);
    }
}

// ---- Activity-driven SMU idle-DPM governor ----

void smu_idle_dpm_start(DeviceContext &dev, SMUContext &smu,
                        bool dpmEnabled, bool idleClamp,
                        IdleDpmBusyFn hwBusyFn, void *hwBusyCtx,
                        IdleDpmBusyFn kcqBusyFn, void *kcqBusyCtx) {
    const uint64_t nowNs = power_now_ns();
    {
        SmuSeq seq;
        if (!seq.held) return;
        gIdleDev       = &dev;
        gIdleSmu       = &smu;
        gIdleHwBusyFn  = hwBusyFn;
        gIdleHwBusyCtx = hwBusyCtx;
        smu.idleDpm.init(dpmEnabled, idleClamp, nowNs);
        idle_publish_low(&smu);
    }
    compute_power_init(dev, smu, kcqBusyFn, kcqBusyCtx);

#ifdef KERNEL
    if (!gIdleWL) {
        gIdleWL = IOWorkLoop::workLoop();
        if (gIdleWL) {
            gIdleTimer = IOTimerEventSource::timerEventSource(gIdleWL, &idle_dpm_timer_cb);
            if (!gIdleTimer || gIdleWL->addEventSource(gIdleTimer) != kIOReturnSuccess) {
                if (gIdleTimer) { gIdleTimer->release(); gIdleTimer = nullptr; }
                gIdleWL->release();
                gIdleWL = nullptr;
            } else {
                (void)gIdleTimer->setTimeoutMS(kIdlePollMs);
            }
        }
    }
#endif
}

void smu_idle_dpm_stop(bool unclampGfxclk) {
#ifdef KERNEL
    if (gIdleTimer && gIdleWL) {
        gIdleTimer->cancelTimeout();
        gIdleWL->removeEventSource(gIdleTimer);
    }
    if (gIdleTimer) { gIdleTimer->release(); gIdleTimer = nullptr; }
    if (gIdleWL)    { gIdleWL->release();    gIdleWL    = nullptr; }
#endif

    compute_power_stop(/*detach=*/true);

    DeviceContext *dev = gIdleDev;
    SMUContext    *smu = gIdleSmu;
    if (unclampGfxclk && dev && smu) {
        (void)smu_teardown_unclamp_gfxclk(*dev, *smu);
    } else if (smu) {
        smu->idleDpm.currentState    = rdna4pwr::IdleDpmGovernor::kStateAuto;
        smu->idleDpm.lowProbePending = false;
    }
    gIdleDev       = nullptr;
    gIdleSmu       = nullptr;
    gIdleHwBusyFn  = nullptr;
    gIdleHwBusyCtx = nullptr;
    __atomic_store_n(&gIdleIsLow, 0u, __ATOMIC_RELEASE);
}

void smu_idle_dpm_note_activity(bool canBlock, bool heavy) {
    const uint64_t nowNs = power_now_ns();
    __atomic_store_n(&gIdleLastActNs, nowNs, __ATOMIC_RELEASE);
    if (heavy) {
        __atomic_store_n(&gIdleHeavyPending, 1u, __ATOMIC_RELEASE);
    } else {
        __atomic_fetch_add(&gIdleLightSubmits, 1u, __ATOMIC_RELAXED);
    }

    if (!canBlock) {
        if (heavy && __atomic_load_n(&gIdleIsLow, __ATOMIC_ACQUIRE) != 0u) {
            smu_idle_dpm_kick_async(/*immediate=*/true);
        }
        return;
    }

    if (heavy && __atomic_load_n(&gIdleIsLow, __ATOMIC_ACQUIRE) != 0u) {
        SmuSeq seq;
        if (!seq.held || !gIdleDev || !gIdleSmu) return;
        const auto act = gIdleSmu->idleDpm.on_activity(nowNs);
        if (act == rdna4pwr::IdleDpmAction::SetAuto &&
            gIdleDev->smuOnline && !gIdleDev->graphicsPowerQuarantined() &&
            !gIdleSmu->sleepPending && !gIdleSmu->wakeUnverified) {
            const kern_return_t kr = smu_set_power_state(*gIdleDev, SMUPowerState::Auto);
            gIdleSmu->idleDpm.commit(act, kr == kIOReturnSuccess);
            idle_publish_low(gIdleSmu);
        }
    }
}

void smu_idle_dpm_manual_override(uint32_t state) {
    SmuSeq seq;
    if (!seq.held || !gIdleSmu) return;
    gIdleSmu->idleDpm.on_manual_override(state);
    idle_publish_low(gIdleSmu);
}

bool smu_idle_dpm_is_low() {
    return __atomic_load_n(&gIdleIsLow, __ATOMIC_ACQUIRE) != 0u;
}

void smu_idle_dpm_kick_async(bool immediate) {
#ifdef KERNEL
    if (gIdleTimer) {
        (void)gIdleTimer->setTimeoutMS(immediate ? kIdleKickMs : kIdlePollMs);
    }
#else
    (void)immediate;
#endif
}

void smu_idle_dpm_arm_poll() {
#ifdef KERNEL
    if (gIdleTimer) {
        (void)gIdleTimer->setTimeoutMS(kIdlePollMs);
    }
#endif
}

} // namespace amdgpu
