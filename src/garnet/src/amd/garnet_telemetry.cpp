//
//  garnet_telemetry.cpp - demand-triggered async SMU/THM telemetry v2 controller.
//  Reads execute in <100 ns with zero locks and zero SMU/MMIO traffic; when the
//  cached snapshot is >= 1 s old, a non-blocking thread_call_enter() refreshes
//  from SMU under SmuSeq asynchronously (0 Hz when no monitor polls).
//
#include "garnet_telemetry.hpp"
#include "garnet_telemetry_pure.h"
#include "amdgpu_init.h"
#include "amdgpu_ip.h"
#include "amdgpu_smu.h"
#include "native_s1c.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>

namespace amdgpu {

namespace {

DeviceContext *gTelemDev          { nullptr };
SMUContext    *gTelemSmu          { nullptr };
uint32_t       gTelemThmBaseDword { 0u };
uint64_t       gTelemRmmioSize    { 0ull };

IOLock        *gTelemLock         { nullptr };
thread_call_t  gTelemCall         { nullptr };
uint32_t       gTelemReady        { 0u };
uint32_t       gTelemPending      { 0u }; // 1 while scheduled or running in telemetry_refresh_cb
uint32_t       gTelemWantRefresh  { 0u };
int            gTelemDrainEvent   { 0 };

bool ensure_telem_lock() {
	if (__atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE) != nullptr) return true;
	IOLock *l = IOLockAlloc();
	if (!l) return false;
	if (!OSCompareAndSwapPtr(nullptr, l, &gTelemLock)) {
		IOLockFree(l);
	}
	return __atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE) != nullptr;
}

garnet_telem::TelemetryV2Cache gTelemCache {};

uint32_t gMemVramKnown { 0u };
uint64_t gMemRealVram  { 0ull };
uint64_t gMemPoolFree  { 0ull };
uint64_t gMemPoolUsed  { 0ull };
uint64_t gMemSysUsed   { 0ull };

inline uint64_t telem_now_ns() {
	uint64_t t = 0ull, ns = 0ull;
	clock_get_uptime(&t);
	absolutetime_to_nanoseconds(t, &ns);
	return ns;
}

void telemetry_refresh_cb(thread_call_param_t, thread_call_param_t) {
	const bool ready = __atomic_load_n(&gTelemReady, __ATOMIC_SEQ_CST) != 0u;
	DeviceContext *dev = __atomic_load_n(&gTelemDev, __ATOMIC_ACQUIRE);
	SMUContext *smu = __atomic_load_n(&gTelemSmu, __ATOMIC_ACQUIRE);
	const bool hung = n1c_hung();

	if (ready && dev != nullptr && !hung) {
		const uint64_t nowNs = telem_now_ns();
		bool hasPrev = false;
		uint64_t prevTs = 0ull;
		GarnetTelemetryV2 prevSnap {};
		(void)garnet_telem::cache_read(gTelemCache, &hasPrev, &prevTs, &prevSnap);

		if (garnet_telem::needs_refresh(hasPrev, prevTs, nowNs)) {
			GarnetTelemetryV2 snap {};

			const bool canSmu = (smu != nullptr) &&
			                    garnet_telem::can_poll_smu(
			                        ready,
			                        dev->smuOnline,
			                        smu->sleepPending,
			                        smu->wakeUnverified,
			                        dev->graphicsPowerQuarantined(),
			                        hung);
			if (canSmu) {
				SmuSeq smuSeq;
				if (smuSeq.held &&
				    __atomic_load_n(&gTelemReady, __ATOMIC_SEQ_CST) != 0u &&
				    !dev->graphicsPowerQuarantined() && !smu->sleepPending) {
					SmuMetricsResult smuRes {};
					if (smu_read_metrics(*dev, &smuRes) == kIOReturnSuccess) {
						garnet_telem::SmuTelemetryInput in {};
						in.layoutVerified   = smuRes.layout_verified;
						in.valuesPlausible  = smuRes.values_plausible;
						in.avgGfxActivity   = smuRes.metrics.AverageGfxActivity;
						in.effGfxClkMhz     = smu_effective_gfxclk_mhz(smuRes.metrics);
						in.memClkMhz        = smuRes.metrics.CurrClock[SMUClk::UCLK];
						in.edgeTempC        = static_cast<int32_t>(smuRes.metrics.AvgTemperature[SMUTemp::EDGE]);
						in.totalBoardPowerW = smuRes.metrics.AverageTotalBoardPower;
						in.socketPowerW     = smuRes.metrics.AverageSocketPower;
						in.fanRpm           = smuRes.metrics.AvgFanRpm;
						in.fanPwmPct        = smuRes.metrics.AvgFanPwm;
						(void)garnet_telem::decode_smu_sample(in, &snap);
					}
				}
			}

			// Multi-SKU fallback: read THM MMIO only when IP discovery resolved IPBlock::THM.
			const uint32_t thmBase = __atomic_load_n(&gTelemThmBaseDword, __ATOMIC_ACQUIRE);
			const uint64_t mmioSz = __atomic_load_n(&gTelemRmmioSize, __ATOMIC_ACQUIRE);
			if (((snap.valid_mask & (GARNET_TELEM2_TEMP | GARNET_TELEM2_FAN_RPM)) !=
			     (GARNET_TELEM2_TEMP | GARNET_TELEM2_FAN_RPM)) &&
			    thmBase != 0u && dev->rmmio != nullptr &&
			    !dev->graphicsPowerQuarantined() &&
			    __atomic_load_n(&gTelemReady, __ATOMIC_SEQ_CST) != 0u) {
				uint32_t tempOff = 0u, tachOff = 0u;
				if (garnetthm::reg_byte_offset(thmBase, THMRegs::TCON_CUR_TMP, mmioSz, &tempOff) &&
				    garnetthm::reg_byte_offset(thmBase, THMRegs::CG_TACH_STATUS, mmioSz, &tachOff)) {
					const uint32_t rawT = dev->rmmio[tempOff >> 2];
					const uint32_t rawF = dev->rmmio[tachOff >> 2];
					int32_t t = 0;
					uint32_t f = 0u;
					const bool tOk = garnetthm::decode_temp_c(rawT, &t);
					const bool fOk = garnetthm::decode_fan_rpm(rawF, &f);
					garnet_telem::apply_thm_fallback(&snap, tOk, t, fOk, f);
				}
			}

			if ((snap.valid_mask & GARNET_TELEM2_DEVICE_UTIL) == 0u) {
				garnet_telem::apply_ring_busy_fallback(&snap, n1c_rings_busy());
			}

			garnet_telem::cache_write(gTelemCache, nowNs, snap);
		}
	}

	if (IOLock *lk = __atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE)) {
		IOLockLock(lk);
		gTelemPending = 0u;
		__atomic_store_n(&gTelemWantRefresh, 0u, __ATOMIC_RELEASE);
		IOLockWakeup(lk, &gTelemDrainEvent, false);
		IOLockUnlock(lk);
	} else {
		__atomic_store_n(&gTelemPending, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&gTelemWantRefresh, 0u, __ATOMIC_RELEASE);
	}
}

} // namespace

void telemetry_v2_init(DeviceContext &dev, SMUContext &smu,
                       uint32_t thmBaseDword, uint64_t rmmioSize) {
	if (!ensure_telem_lock()) return;
	telemetry_v2_quiesce();
	__atomic_store_n(&gTelemDev, &dev, __ATOMIC_RELEASE);
	__atomic_store_n(&gTelemSmu, &smu, __ATOMIC_RELEASE);
	__atomic_store_n(&gTelemThmBaseDword, thmBaseDword, __ATOMIC_RELEASE);
	__atomic_store_n(&gTelemRmmioSize, rmmioSize, __ATOMIC_RELEASE);
	if (__atomic_load_n(&gTelemCall, __ATOMIC_ACQUIRE) == nullptr) {
		thread_call_t c = thread_call_allocate(&telemetry_refresh_cb, nullptr);
		__atomic_store_n(&gTelemCall, c, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&gTelemWantRefresh, 0u, __ATOMIC_RELEASE);
	const bool canArm = !dev.graphicsPowerQuarantined() && (dev.smuOnline || thmBaseDword != 0u);
	__atomic_store_n(&gTelemReady, canArm ? 1u : 0u, __ATOMIC_RELEASE);
}

void telemetry_v2_arm(bool ready) {
	if (!ready) {
		telemetry_v2_quiesce();
		return;
	}
	DeviceContext *dev = __atomic_load_n(&gTelemDev, __ATOMIC_ACQUIRE);
	const uint32_t thmBase = __atomic_load_n(&gTelemThmBaseDword, __ATOMIC_ACQUIRE);
	const bool canArm = dev != nullptr && !dev->graphicsPowerQuarantined() &&
	                    (dev->smuOnline || thmBase != 0u);
	__atomic_store_n(&gTelemWantRefresh, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gTelemReady, canArm ? 1u : 0u, __ATOMIC_RELEASE);
}

void telemetry_v2_quiesce() {
	if (!ensure_telem_lock()) {
		__atomic_store_n(&gTelemReady, 0u, __ATOMIC_SEQ_CST);
		return;
	}
	IOLock *lk = __atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE);
	IOLockLock(lk);
	__atomic_store_n(&gTelemReady, 0u, __ATOMIC_SEQ_CST);
	while (gTelemPending != 0u) {
		thread_call_t c = __atomic_load_n(&gTelemCall, __ATOMIC_ACQUIRE);
		if (c != nullptr && thread_call_cancel(c)) {
			// Successfully dequeued before callback started: it will never run.
			gTelemPending = 0u;
			break;
		}
		// thread_call_cancel() returned FALSE: callback was already dequeued or is
		// executing right now. Sleep until telemetry_refresh_cb() finishes and wakes us.
		(void)IOLockSleep(lk, &gTelemDrainEvent, THREAD_UNINT);
	}
	__atomic_store_n(&gTelemWantRefresh, 0u, __ATOMIC_RELEASE);
	IOLockUnlock(lk);
}

void telemetry_v2_teardown() {
	telemetry_v2_quiesce();
	thread_call_t c = __atomic_exchange_n(&gTelemCall, static_cast<thread_call_t>(nullptr), __ATOMIC_ACQ_REL);
	if (c != nullptr) {
		(void)thread_call_free(c);
	}
	__atomic_store_n(&gTelemDev, static_cast<DeviceContext *>(nullptr), __ATOMIC_RELEASE);
	__atomic_store_n(&gTelemSmu, static_cast<SMUContext *>(nullptr), __ATOMIC_RELEASE);
}

void telemetry_v2_update_vram(uint64_t realVramBytes, uint64_t poolFreeBytes, uint64_t poolUsedBytes) {
	if (realVramBytes == 0ull) return;
	__atomic_store_n(&gMemRealVram, realVramBytes, __ATOMIC_RELAXED);
	__atomic_store_n(&gMemPoolFree, poolFreeBytes, __ATOMIC_RELAXED);
	__atomic_store_n(&gMemPoolUsed, poolUsedBytes, __ATOMIC_RELAXED);
	__atomic_store_n(&gMemVramKnown, 1u, __ATOMIC_RELEASE);
}

void telemetry_v2_sync_vram(const BringupContext *ctx) {
	if (ctx == nullptr || ctx->gmc.real_vram_size == 0ull) return;
	uint64_t poolFree = 0ull;
	uint64_t poolUsed = 0ull;
	if (ctx->gmc.vram_alloc.is_inited()) {
		poolFree += ctx->gmc.vram_alloc.bytes_free();
		poolUsed += ctx->gmc.vram_alloc.bytes_used();
	}
	if (ctx->gmc.vram_alloc_hi.is_inited()) {
		poolFree += ctx->gmc.vram_alloc_hi.bytes_free();
		poolUsed += ctx->gmc.vram_alloc_hi.bytes_used();
	}
	telemetry_v2_update_vram(ctx->gmc.real_vram_size, poolFree, poolUsed);
}

void telemetry_v2_add_sys(uint64_t bytes) {
	if (bytes != 0ull) __atomic_add_fetch(&gMemSysUsed, bytes, __ATOMIC_RELAXED);
}

void telemetry_v2_sub_sys(uint64_t bytes) {
	if (bytes == 0ull) return;
	uint64_t cur = __atomic_load_n(&gMemSysUsed, __ATOMIC_RELAXED);
	for (;;) {
		const uint64_t next = (cur >= bytes) ? (cur - bytes) : 0ull;
		if (__atomic_compare_exchange_n(&gMemSysUsed, &cur, next, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
	}
}

int32_t telemetry_v2_read(GarnetTelemetryV2 *out) {
	if (out == nullptr) return static_cast<int32_t>(kIOReturnBadArgument);
	*out = GarnetTelemetryV2 {};

	const bool ready = __atomic_load_n(&gTelemReady, __ATOMIC_ACQUIRE) != 0u;
	const bool hung = n1c_hung();
	const uint64_t nowNs = telem_now_ns();

	bool hasSample = false;
	uint64_t sampleNs = 0ull;
	GarnetTelemetryV2 snap {};
	if (garnet_telem::cache_read(gTelemCache, &hasSample, &sampleNs, &snap) && hasSample) {
		*out = snap;
	}

	const bool vramKnown = __atomic_load_n(&gMemVramKnown, __ATOMIC_ACQUIRE) != 0u;
	const uint64_t realVram = __atomic_load_n(&gMemRealVram, __ATOMIC_RELAXED);
	const uint64_t poolFree = __atomic_load_n(&gMemPoolFree, __ATOMIC_RELAXED);
	const uint64_t poolUsed = __atomic_load_n(&gMemPoolUsed, __ATOMIC_RELAXED);
	const uint64_t sysUsed = __atomic_load_n(&gMemSysUsed, __ATOMIC_RELAXED);
	garnet_telem::apply_memory_snapshot(out, vramKnown, realVram, poolFree, poolUsed, true, sysUsed);

	if (garnet_telem::should_schedule_refresh(ready, hung, hasSample, sampleNs, nowNs)) {
		if (__atomic_exchange_n(&gTelemWantRefresh, 1u, __ATOMIC_ACQ_REL) == 0u) {
			bool entered = false;
			if (IOLock *lk = __atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE)) {
				IOLockLock(lk);
				if (__atomic_load_n(&gTelemReady, __ATOMIC_SEQ_CST) != 0u && gTelemPending == 0u) {
					thread_call_t c = __atomic_load_n(&gTelemCall, __ATOMIC_ACQUIRE);
					if (c != nullptr) {
						gTelemPending = 1u;
						(void)thread_call_enter(c);
						entered = true;
					}
				}
				IOLockUnlock(lk);
			}
			if (!entered) {
				__atomic_store_n(&gTelemWantRefresh, 0u, __ATOMIC_RELEASE);
			}
		}
	}

	return (out->valid_mask != 0u || (ready && !hung))
	    ? static_cast<int32_t>(kIOReturnSuccess)
	    : static_cast<int32_t>(kIOReturnNotReady);
}

} // namespace amdgpu
