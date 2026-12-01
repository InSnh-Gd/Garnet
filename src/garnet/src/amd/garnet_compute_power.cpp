#include "amdgpu_smu.h"
#include "amdgpu_log.h"
#include <kern/clock.h>

namespace amdgpu {

namespace {

DeviceContext *gCpwDev        { nullptr };
SMUContext    *gCpwSmu        { nullptr };
IdleDpmBusyFn  gCpwKcqBusyFn  { nullptr };
void          *gCpwKcqBusyCtx { nullptr };
rdna4cpw::State gCpwState     {};
uint32_t       gCpwFailedMask { 0u };
bool           gCpwMaskLogged { false };
bool           gCpwDsLogged   { false };

volatile uint64_t gCpwLastKcqNs   { 0ull };
volatile uint32_t gCpwSnapApplied { rdna4cpw::kWorkloadDefault };
volatile uint32_t gCpwSnapMode    { static_cast<uint32_t>(rdna4cpw::Mode::Auto) };
volatile uint32_t gCpwSnapActive  { 0u };
volatile uint32_t gCpwSnapDs      { static_cast<uint32_t>(rdna4cpw::DsState::Unsupported) };
volatile uint32_t gCpwMaskBlocked { 0u };

inline uint64_t cpw_now_ns() {
	uint64_t t = 0, ns = 0;
	clock_get_uptime(&t);
	absolutetime_to_nanoseconds(t, &ns);
	return ns;
}

inline bool cpw_gate_ok(const DeviceContext *dev, const SMUContext *smu) {
	return dev != nullptr && smu != nullptr && dev->smuOnline &&
	       !dev->graphicsPowerQuarantined() && !smu->sleepPending && !smu->wakeUnverified;
}

void cpw_publish_locked() {
	__atomic_store_n(&gCpwSnapApplied, gCpwState.applied, __ATOMIC_RELEASE);
	__atomic_store_n(&gCpwSnapMode, static_cast<uint32_t>(gCpwState.mode), __ATOMIC_RELEASE);
	__atomic_store_n(&gCpwSnapActive, gCpwState.active ? 1u : 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gCpwSnapDs, static_cast<uint32_t>(gCpwState.ds), __ATOMIC_RELEASE);
	__atomic_store_n(&gCpwMaskBlocked, (gCpwFailedMask != 0u && !gCpwState.active) ? 1u : 0u,
	                 __ATOMIC_RELEASE);
}

kern_return_t cpw_apply_locked(const DeviceContext &dev, const rdna4cpw::Plan &p) {
	bool maskOk = true;
	bool dsOk   = true;
	kern_return_t err = kIOReturnSuccess;

	if (p.ds > 0) {
		const kern_return_t r = smu_send_msg_with_param(
		    dev, PPSMC::EnableSmuFeaturesLow, rdna4cpw::kDsGfxclkMask, nullptr);
		dsOk = (r == kIOReturnSuccess);
		if (!dsOk && !gCpwDsLogged) {
			gCpwDsLogged = true;
			SMU_LOG("compute-power: EnableSmuFeaturesLow(DS_GFXCLK) failed kr=0x%x", (unsigned)r);
		}
	}

	if (p.sendMask) {
		if (gCpwFailedMask != 0u && gCpwFailedMask == p.mask) {
			maskOk = false;
			err = kIOReturnError;
		} else {
			const kern_return_t r = smu_send_msg_with_param(
			    dev, PPSMC::SetWorkloadMask, p.mask, nullptr);
			maskOk = (r == kIOReturnSuccess);
			if (maskOk) {
				gCpwFailedMask = 0u;
			} else {
				gCpwFailedMask = p.mask;
				err = r;
				if (!gCpwMaskLogged) {
					gCpwMaskLogged = true;
					SMU_LOG("compute-power: SetWorkloadMask(0x%x) failed kr=0x%x (fail-open)",
					        p.mask, (unsigned)r);
				}
			}
		}
	}

	if (p.ds < 0 && (!p.sendMask || maskOk)) {
		const kern_return_t r = smu_send_msg_with_param(
		    dev, PPSMC::DisableSmuFeaturesLow, rdna4cpw::kDsGfxclkMask, nullptr);
		dsOk = (r == kIOReturnSuccess);
		if (!dsOk && !gCpwDsLogged) {
			gCpwDsLogged = true;
			SMU_LOG("compute-power: DisableSmuFeaturesLow(DS_GFXCLK) failed kr=0x%x (fail-open)",
			        (unsigned)r);
		}
	}

	rdna4cpw::commit(gCpwState, p, maskOk, dsOk);
	cpw_publish_locked();
	return err;
}

bool cpw_eval_locked(uint64_t nowNs, bool kcqBusy, kern_return_t *outErr) {
	if (outErr) *outErr = kIOReturnSuccess;
	if (!cpw_gate_ok(gCpwDev, gCpwSmu)) return false;

	const uint64_t atomNs = __atomic_load_n(&gCpwLastKcqNs, __ATOMIC_ACQUIRE);
	if (atomNs > gCpwState.lastKcqNs) gCpwState.lastKcqNs = atomNs;

	const bool want = rdna4cpw::want_active(gCpwState.mode, nowNs, gCpwState.lastKcqNs, kcqBusy);
	const rdna4cpw::Plan p = rdna4cpw::plan(gCpwState, want);
	if (p.sendMask || p.ds != 0) {
		const kern_return_t err = cpw_apply_locked(*gCpwDev, p);
		if (outErr) *outErr = err;
	}
	return gCpwState.mode == rdna4cpw::Mode::Auto && gCpwState.active;
}

}  // namespace

void compute_power_init(DeviceContext &dev, SMUContext &smu,
                        IdleDpmBusyFn kcqBusyFn, void *kcqBusyCtx) {
	SmuSeq seq;
	if (!seq.held) return;

	const uint32_t prevVideoReq = gCpwState.videoReq;
	const uint32_t prevApplied  = gCpwState.applied;
	gCpwDev        = &dev;
	gCpwSmu        = &smu;
	gCpwKcqBusyFn  = kcqBusyFn;
	gCpwKcqBusyCtx = kcqBusyCtx;
	gCpwState      = rdna4cpw::State{};
	gCpwState.videoReq = prevVideoReq;
	gCpwState.applied  = (prevApplied != 0u) ? prevApplied : rdna4cpw::kWorkloadDefault;
	gCpwFailedMask = 0u;
	gCpwMaskLogged = false;
	gCpwDsLogged   = false;
	__atomic_store_n(&gCpwLastKcqNs, 0ull, __ATOMIC_RELEASE);

	if (cpw_gate_ok(&dev, &smu)) {
		uint32_t runningLow = 0u;
		const kern_return_t r = smu_send_msg_with_param(
		    dev, PPSMC::GetRunningSmuFeaturesLow, 0u, &runningLow);
		if (r == kIOReturnSuccess && (runningLow & rdna4cpw::kDsGfxclkMask) != 0u) {
			gCpwState.ds = rdna4cpw::DsState::Enabled;
		}
		SMU_LOG("compute-power: init runningLow=0x%x ds=%u",
		        runningLow, static_cast<uint32_t>(gCpwState.ds));
	}
	cpw_publish_locked();
}

void compute_power_note_kcq_submit() {
	const uint64_t nowNs = cpw_now_ns();
	__atomic_store_n(&gCpwLastKcqNs, nowNs, __ATOMIC_RELEASE);

	if (__atomic_load_n(&gCpwSnapActive, __ATOMIC_ACQUIRE) != 0u) return;
	if (__atomic_load_n(&gCpwSnapMode, __ATOMIC_ACQUIRE) ==
	    static_cast<uint32_t>(rdna4cpw::Mode::ForceOff)) return;
	if (__atomic_load_n(&gCpwMaskBlocked, __ATOMIC_ACQUIRE) != 0u) return;

	bool needPoll = false;
	{
		SmuSeq seq;
		if (!seq.held) return;
		needPoll = cpw_eval_locked(nowNs, /*kcqBusy=*/true, nullptr);
	}
	if (needPoll) smu_idle_dpm_arm_poll();
}

void compute_power_tick(uint64_t nowNs) {
	SmuSeq seq;
	if (!seq.held) return;
	const bool kcqBusy = (gCpwKcqBusyFn != nullptr) && gCpwKcqBusyFn(gCpwKcqBusyCtx);
	(void)cpw_eval_locked(nowNs, kcqBusy, nullptr);
}

kern_return_t compute_power_send_video_mask(const DeviceContext &dev, uint32_t mask) {
	if (!dev.smuOnline) return kIOReturnNotReady;
	SmuSeq seq;
	if (!seq.held) return kIOReturnNoResources;

	gCpwState.videoReq = mask;
	gCpwFailedMask     = 0u;
	if (gCpwDev == &dev && gCpwSmu != nullptr &&
	    (dev.graphicsPowerQuarantined() || gCpwSmu->sleepPending || gCpwSmu->wakeUnverified)) {
		gCpwState.dirty = true;
		cpw_publish_locked();
		return kIOReturnNotReady;
	}

	const uint32_t composed = rdna4cpw::compose(mask, gCpwState.active);
	const kern_return_t r = smu_send_msg_with_param(dev, PPSMC::SetWorkloadMask, composed, nullptr);
	if (r == kIOReturnSuccess) {
		gCpwState.applied = composed;
		gCpwState.dirty   = false;
	} else {
		gCpwState.dirty = true;
	}
	cpw_publish_locked();
	return r;
}

kern_return_t compute_power_set_mode(const DeviceContext &dev, rdna4cpw::Mode mode,
                                     uint32_t *outApplied) {
	bool needPoll = false;
	kern_return_t err = kIOReturnSuccess;
	{
		SmuSeq seq;
		if (!seq.held) return kIOReturnNoResources;
		if (gCpwDev != &dev || !cpw_gate_ok(gCpwDev, gCpwSmu)) {
			if (outApplied) *outApplied = gCpwState.applied;
			return kIOReturnNotReady;
		}
		gCpwState.mode = mode;
		gCpwFailedMask = 0u;
		const bool kcqBusy = (gCpwKcqBusyFn != nullptr) && gCpwKcqBusyFn(gCpwKcqBusyCtx);
		needPoll = cpw_eval_locked(cpw_now_ns(), kcqBusy, &err);
		if (outApplied) *outApplied = gCpwState.applied;
	}
	if (needPoll) smu_idle_dpm_arm_poll();
	return err;
}

void compute_power_on_resume() {
	SmuSeq seq;
	if (!seq.held) return;
	rdna4cpw::on_resume(gCpwState);
	gCpwFailedMask = 0u;
	cpw_publish_locked();
}

void compute_power_stop(bool detach) {
	SmuSeq seq;
	if (!seq.held) return;
	if (cpw_gate_ok(gCpwDev, gCpwSmu)) {
		gCpwFailedMask = 0u;
		const rdna4cpw::Plan p = rdna4cpw::plan(gCpwState, /*wantActive=*/false);
		if (p.sendMask || p.ds != 0) {
			(void)cpw_apply_locked(*gCpwDev, p);
		}
	}
	if (detach) {
		gCpwDev        = nullptr;
		gCpwSmu        = nullptr;
		gCpwKcqBusyFn  = nullptr;
		gCpwKcqBusyCtx = nullptr;
		gCpwState.lastKcqNs = 0ull;
		__atomic_store_n(&gCpwLastKcqNs, 0ull, __ATOMIC_RELEASE);
	}
	cpw_publish_locked();
}

bool compute_power_needs_poll() {
	return __atomic_load_n(&gCpwSnapMode, __ATOMIC_ACQUIRE) ==
	           static_cast<uint32_t>(rdna4cpw::Mode::Auto) &&
	       __atomic_load_n(&gCpwSnapActive, __ATOMIC_ACQUIRE) != 0u;
}

void compute_power_snapshot(ComputePowerSnapshot *out) {
	if (out == nullptr) return;
	out->workloadApplied = __atomic_load_n(&gCpwSnapApplied, __ATOMIC_ACQUIRE);
	out->mode            = __atomic_load_n(&gCpwSnapMode, __ATOMIC_ACQUIRE);
	out->active          = __atomic_load_n(&gCpwSnapActive, __ATOMIC_ACQUIRE);
	out->dsState         = __atomic_load_n(&gCpwSnapDs, __ATOMIC_ACQUIRE);
}

}  // namespace amdgpu
