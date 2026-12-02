#include "dcn/dcn41_vbl_irq_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_fams2_runtime_pure.h"
#include "dcn/dcn41_hpd_pure.h"
#include "dcn/primary_fb_pure.h"
#include "amd/garnet_power_policy_pure.h"
#include "amd/rdna4_sleep_pure.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using IOSelect = uint32_t;
using UInt32 = uint32_t;
using IOReturn = int;
using IODisplayModeID = int32_t;
using IOIndex = int32_t;
using vm_size_t = size_t;
using kern_return_t = IOReturn;
struct IOService {};
constexpr IOSelect kIOFBVBLInterruptType = 0x76626c20u;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnUnsupported = 1;
constexpr IOReturn kIOReturnBadArgument = 2;
constexpr IOReturn kIOReturnNoMemory = 3;
constexpr IOReturn kIOReturnNotReady = 4;
constexpr IOReturn kIOReturnError = 5;
constexpr IOReturn kIOReturnBusy = 6;
constexpr UInt32 kEnabledInterruptState = 1;

static bool gDisplayLeaseHeld = false;
static unsigned gLockOrderViolations = 0u;
static bool gRecordTrace = false;
static std::vector<std::string> gTrace;
static bool gMockScanActive = false;
static bool gMockTxnAllowed = true;
static unsigned gModeChangeCalls = 0u;

static void trace_push(const char *ev) {
	if (gRecordTrace) gTrace.emplace_back(ev);
}

struct OSObject {
	std::atomic<int> retainCount{1};
	void retain() { ++retainCount; }
	void release() { --retainCount; }
};
struct OSData : OSObject {
	static OSData *withBytes(const void *, unsigned) { return nullptr; }
};
struct IOLock {
	std::mutex mutex;
	bool held = false;
	bool forbidUnderLease = false;
	void (*beforeLock)() = nullptr;
};
void IOLockLock(IOLock *lock) {
	if (lock->forbidUnderLease && gDisplayLeaseHeld) ++gLockOrderViolations;
	if (lock->beforeLock) lock->beforeLock();
	lock->mutex.lock();
	lock->held = true;
}
void IOLockUnlock(IOLock *lock) { lock->held = false; lock->mutex.unlock(); }
#define OSDynamicCast(type, object) static_cast<type *>(object)
static inline void rdna4_test_log(const char *, ...) {}
#define RDNA4LOG(...) rdna4_test_log(__VA_ARGS__)

struct IOTimerEventSource;
struct IOWorkLoop : OSObject {
	std::recursive_mutex gate;
	IOTimerEventSource *source = nullptr;
	unsigned removedCount = 0;
	void removeEventSource(IOTimerEventSource *s);
};

struct IOTimerEventSource : OSObject {
	IOWorkLoop *workLoop = nullptr;
	IOLock *forbiddenOuterLock = nullptr;
	void (*action)(OSObject *, IOTimerEventSource *) = nullptr;
	OSObject *owner = nullptr;
	bool enabled = false;
	bool scheduled = false;
	unsigned period = 0;
	unsigned periodMs = 0;
	bool setTimeoutSawForbiddenLock = false;
	void enable() {
		if (workLoop) workLoop->gate.lock();
		enabled = true;
		if (workLoop) workLoop->gate.unlock();
	}
	void disable() {
		if (workLoop) workLoop->gate.lock();
		enabled = false;
		if (workLoop) workLoop->gate.unlock();
	}
	void cancelTimeout() {
		if (workLoop) workLoop->gate.lock();
		scheduled = false;
		if (workLoop) workLoop->gate.unlock();
	}
	void setTimeoutUS(unsigned timeout) { period = timeout; scheduled = true; }
	IOReturn setTimeoutMS(unsigned timeoutMs) {
		if (forbiddenOuterLock && forbiddenOuterLock->held) {
			setTimeoutSawForbiddenLock = true;
		}
		if (workLoop) workLoop->gate.lock();
		if (enabled) {
			periodMs = timeoutMs;
			scheduled = true;
		}
		if (workLoop) workLoop->gate.unlock();
		return kIOReturnSuccess;
	}
};

void IOWorkLoop::removeEventSource(IOTimerEventSource *s) {
	gate.lock();
	if (source == s) {
		source = nullptr;
		if (s) s->workLoop = nullptr;
		++removedCount;
	}
	gate.unlock();
}

using IOFBInterruptProc = void (*)(OSObject *, void *);
namespace rdna4dcn {
static bool gMockDalDmubFaulted = false;
static bool dcn_dal_dmub_faulted() { return gMockDalDmubFaulted; }
static bool scanActive() { return gMockScanActive; }
static void scanEscape(const char *) {
	trace_push(gDisplayLeaseHeld ? "scanEscape" : "scanEscape_NO_LEASE");
}
static void scanEscapeModeChange(const char *why) { scanEscape(why); }
}
static void rdna4disp_on_mode_change() {
	++gModeChangeCalls;
	trace_push("dispModeChange");
}
struct GarnetExclusiveDisplayTxn {
	bool ok { false };
	explicit GarnetExclusiveDisplayTxn(uint32_t) {
		ok = gMockTxnAllowed;
		if (ok) {
			gDisplayLeaseHeld = true;
			trace_push("txnBeginX");
		}
	}
	~GarnetExclusiveDisplayTxn() {
		if (ok) {
			trace_push("txnEndX");
			gDisplayLeaseHeld = false;
		}
	}
	GarnetExclusiveDisplayTxn(const GarnetExclusiveDisplayTxn &) = delete;
	GarnetExclusiveDisplayTxn &operator=(const GarnetExclusiveDisplayTxn &) = delete;
};
namespace amdgpu {
struct DeviceContext {
	bool smuOnline = true, pinned = true, failPin = false;
	bool graphicsQuarantined = false;
	unsigned pins = 0, unpins = 0;
	bool graphicsPowerQuarantined() const { return graphicsQuarantined; }
};
struct SMUContext {
	bool sleepPending = false, wakeUnverified = false, postWake = false;
	unsigned wakePins = 0;
};
struct BringupContext {
	DeviceContext *dev;
	SMUContext smu;
	bool gfxOffSleepObserved = true;
	uint32_t smuVersion = 0x660001;
};
namespace vcn5 {
static bool quiescedBeforeSmu;
static IOReturn quiesce(BringupContext &ctx) {
	quiescedBeforeSmu = ctx.smu.postWake;
	return kIOReturnSuccess;
}
static void resume(BringupContext &) {}
}
static bool gSmuSeqHeld = false;
struct SmuSeq {
	bool held = true;
	SmuSeq() { gSmuSeqHeld = true; }
	~SmuSeq() { gSmuSeqHeld = false; }
};
enum class GfxOffPowerEvent { WillSleep, WillNotSleep, WillPowerOn, HasPoweredOn, Shutdown };
static IOReturn gfx_off_power_event(DeviceContext &, SMUContext &smu, GfxOffPowerEvent event) {
	if (event == GfxOffPowerEvent::WillSleep || event == GfxOffPowerEvent::Shutdown) {
		smu.sleepPending = true;
		smu.postWake = false;
	} else if (event == GfxOffPowerEvent::WillNotSleep && !smu.wakeUnverified) {
		smu.sleepPending = false;
	}
	return event == GfxOffPowerEvent::WillNotSleep && smu.sleepPending ? kIOReturnNotReady : kIOReturnSuccess;
}
static IOReturn smu_pin_uclk_top(DeviceContext &dev) {
	++dev.pins;
	if (dev.failPin) return kIOReturnNotReady;
	dev.pinned = true;
	return kIOReturnSuccess;
}
static IOReturn smu_set_uclk_hard_min(DeviceContext &dev, unsigned) {
	++dev.unpins;
	dev.pinned = false;
	return kIOReturnSuccess;
}
static bool smu_display_wake_pin_allowed(const SMUContext &smu) { return smu.postWake; }
static unsigned idleDpmStopCalls = 0;
static unsigned teardownUnclampCalls = 0;
static bool unclampedBeforeSmu = false;
static void smu_idle_dpm_stop(bool = true) { ++idleDpmStopCalls; }
static IOReturn smu_teardown_unclamp_gfxclk(const DeviceContext &dev, SMUContext &smu) {
	++teardownUnclampCalls;
	unclampedBeforeSmu = dev.smuOnline && !dev.graphicsPowerQuarantined() && smu.postWake && !smu.sleepPending;
	return kIOReturnSuccess;
}
static IOReturn smu_repin_uclk_after_wake(DeviceContext &dev, SMUContext &smu, uint32_t version) {
	++smu.wakePins;
	if (!smu.postWake || version != 0x660001 || dev.failPin) return kIOReturnNotReady;
	dev.pinned = true;
	return kIOReturnSuccess;
}
static void telemetry_v2_arm(bool) {}
static void telemetry_v2_sync_vram(const BringupContext *) {}
}
struct GarnetDriver : OSObject {
	amdgpu::DeviceContext dev;
	amdgpu::BringupContext bringup{&dev, {}};
	uint64_t generation = 7;
	bool lease = false, contended = false, wakePciReady = true;
	IOLock sleepMutex;
	IOLock *sleepLock = &sleepMutex;
	rdna4sleep::State sleepState;
	uint32_t thmTelemetryReady = 0u;
	uint32_t thmBaseDword = 0u;
	uint32_t thmQuiesceCalls = 0u;
	void quiesceThermalTelemetry() {
		__atomic_store_n(&thmTelemetryReady, 0u, __ATOMIC_SEQ_CST);
		++thmQuiesceCalls;
	}
	void logPciSleepState(const char *) {}
	static IOReturn sleepWakeCallback(void *, void *, UInt32, IOService *, void *, vm_size_t);
	amdgpu::DeviceContext *deviceContext() { return &dev; }
	amdgpu::BringupContext *bringupContext() { return &bringup; }
	bool displayWakePciReady() const { return lease && wakePciReady; }
	bool displayGateBegin(unsigned, uint64_t, uint64_t *token) {
		if (contended) return false;
		lease = true;
		gDisplayLeaseHeld = true;
		*token = 1;
		return true;
	}
	void displayGateEnd(uint64_t) { lease = false; gDisplayLeaseHeld = false; }
	bool queryPrimaryFramebuffer(void *, rdna4peer::PrimaryView *view) {
		*view = rdna4peer::PrimaryView {};
		view->generation = generation;
		view->fbEntryID = 22;
		return lease;
	}
	bool snapshotDisplayState(rdna4peer::Snapshot *snapshot) {
		*snapshot = rdna4peer::Snapshot {};
		snapshot->generation = generation;
		return true;
	}
};
static GarnetDriver *fakeDriver = nullptr;
static amdgpu::BringupContext gBringup{};
static GarnetDriver *retain_driver() {
	if (fakeDriver) fakeDriver->retain();
	return fakeDriver;
}
static unsigned secondaryDrainCalls = 0u;
struct GarnetDisplayNub {
	static void drainSystemTransitions() { ++secondaryDrainCalls; }
};
struct FakeOptc {
	uint32_t value = 0, elapsedUs = 0, lastOffset = 0;
	unsigned reads = 0, maps = 0;
	bool underflowDuringDwell = false;
	void (*beforeFirstRead)() = nullptr;
};
struct MmioAccess { FakeOptc *optc; };
static bool acquire_mmio(FakeOptc *optc, GarnetDriver *, MmioAccess *mmio) {
	++optc->maps;
	mmio->optc = optc;
	return true;
}
static void release_mmio(MmioAccess &) {}
static uint32_t cursor_rd_seg2(void *cookie, uint32_t off) {
	auto &optc = *static_cast<MmioAccess *>(cookie)->optc;
	optc.lastOffset = off;
	if (!optc.reads && optc.beforeFirstRead) optc.beforeFirstRead();
	++optc.reads;
	trace_push("optcProbe");
	return optc.value;
}
static bool cursor_wr_seg2(void *cookie, uint32_t off, uint32_t value) {
	auto &optc = *static_cast<MmioAccess *>(cookie)->optc;
	optc.lastOffset = off;
	optc.value = value;
	return true;
}
static uint32_t mmio_rd_seg(MmioAccess *, uint32_t, uint32_t) { return 0u; }
static void aux_delay_us(void *cookie, uint32_t us) {
	auto &optc = *static_cast<MmioAccess *>(cookie)->optc;
	optc.elapsedUs += us;
	if (optc.underflowDuringDwell) optc.value |= rdna4det::kOptcUnderflowMask;
}
static void ddcpad_sleep_ms(void *, uint32_t) {}
struct AMDGarnetPrimaryFramebuffer : OSObject {
	IOLock lock;
	IOTimerEventSource timer;
	IOLock *fVblLock = &lock;
	IOTimerEventSource *fVblTimer = &timer;
	IOFBInterruptProc fVblProc = nullptr;
	OSObject *fVblTarget = nullptr;
	void *fVblRef = nullptr;
	bool fVblEnabled = false;
	bool fVblHwArmed = false;
	bool fDpmsOff = false;
	bool fStopping = false;
	bool timerAvailable = true;
	bool hwVblAvailable = false;
	uint32_t fVblOtg = 0u;
	uint64_t fakeNowNs = 1000000000ULL;
	uint64_t fVblLastHwNs = 0u;
	uint64_t fVblHwCount = 0u;
	uint64_t fVblTimerCount = 0u;
	unsigned hwSyncCalls = 0u;
	unsigned ackRecoverCalls = 0u;
	bool dispatchHeld = false;
	unsigned drainCalls = 0u;
	IOLock dpmsLock;
	IOLock *fDpmsLock = &dpmsLock;
	FakeOptc optc;
	FakeOptc *fPci = &optc;
	struct { bool found = true, isDp = true, auxValid = true; unsigned otg = 0, aux = 0, hpd = 0, dig = 0; } fActiveOutput;
	unsigned fPowerState = 2, fConnPower = 1;
	bool fSystemSleeping = false;
	IOLock *fHpdLock = nullptr;
	bool fHpdRecoverAllowed = false;
	rdna4hpd::StateMachine fHpdState {};
	IOTimerEventSource *fHpdTimer = nullptr;
	uint64_t hpdNowMs() const { return fakeNowNs / 1000000ULL; }
	void syncHardwareHpd(bool want, GarnetDriver *) { trace_push(want ? "hpdArm" : "hpdDisarm"); }
	void applyHpdTimerAction(const rdna4hpd::Action &, IOTimerEventSource *) {}
	void scheduleHpdWatchdogIfNeeded() {}
	IOLock cursorLock;
	IOLock *fCursorLock = &cursorLock;
	bool fCursorHwAvailable = false, fCursorNeedsProgram = false;
	rdna4fbprimary::ModeTable fModeTable {};
	uint8_t fEdid[rdna4edidmodes::BlockSize] {};
	size_t fEdidLen = rdna4edidmodes::BlockSize;
	uint32_t fMaxDispClkKhz = 1900000u, fMaxDppClkKhz = 1800000u;
	uint64_t fConsoleLen = 64ULL << 20;
	IODisplayModeID fCurrentMode = 1;
	IOIndex fCurrentDepth = 0;
	uint8_t fLinkBpcCap = 10u;
	uint8_t fActiveLinkBpc = 8u;
	bool fFb30Gate = false;
	bool fPeerRegistered = false;
	bool mockApplyResult = true;
	bool mockDepthOnlyResult = true;
	bool lastApplyDeferredPolicy = false;
	int32_t lastPlaneDepth = -1;
	unsigned clearConsoleCalls = 0u;
	unsigned wakeRetrains = 0;
	bool fDet0Expanded = true, fUclkForcePin = false, fUclkUnpinTripped = false;
	uint64_t fPeerGeneration = 7;
	enum class UclkFloor { Unmanaged, Pinned, MayBeLowered };
	UclkFloor fUclkFloor = UclkFloor::Pinned;
	IOLock uclkTimerLock;
	IOLock *fUclkTimerLock = &uclkTimerLock;
	IOWorkLoop uclkWorkLoop;
	IOTimerEventSource uclkTimer;
	IOWorkLoop *fUclkWorkLoop = &uclkWorkLoop;
	IOTimerEventSource *fUclkTimer = &uclkTimer;
	volatile uint32_t fUclkTimerReady = 1u;
	uintptr_t fUclkWatchGeneration = 0;
	uintptr_t fUclkWatchArmedGeneration = 0;
	bool fUclkWatchNeedsArm = false;
	uint8_t fUclkWatchLeaseMisses = 0;
	bool fUclkLeasePinPending = false;
	uint8_t fUclkRecoveryAttempts = 0;
	AMDGarnetPrimaryFramebuffer() {
		dpmsLock.forbidUnderLease = true;
		cursorLock.forbidUnderLease = true;
		uclkWorkLoop.source = &uclkTimer;
		uclkTimer.workLoop = &uclkWorkLoop;
		uclkTimer.forbiddenOuterLock = &dpmsLock;
		uclkTimer.owner = this;
		uclkTimer.action = &AMDGarnetPrimaryFramebuffer::onUclkWatchdog;
		uclkTimer.enabled = true;
	}
	void setProperty(const char *, OSObject *) {}
	bool readLiveHardwareEdid(FakeOptc *, GarnetDriver *) { return false; }
	void rebuildModeTable(uint32_t, uint32_t, uint32_t) {}
	void queryClockCaps(FakeOptc *, GarnetDriver *) {}
	void initCursorSlot(GarnetDriver *) {}
	void registerPeerLocked(GarnetDriver *driver) {
		fPeerRegistered = true;
		trace_push("registerPeer");
		optimizeDet0AndUclkLocked(driver);
	}
	bool allow30Bit() const {
		const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
		const uint8_t eff = (fActiveLinkBpc < fLinkBpcCap) ? fActiveLinkBpc : fLinkBpcCap;
		return rdna4fbprimary::fb30_allowed(fFb30Gate, sinkBpc, eff);
	}
	bool applyPlaneDepthOnlyLocked(IOIndex depth, GarnetDriver *) {
		lastPlaneDepth = static_cast<int32_t>(depth);
		trace_push(gDisplayLeaseHeld ? "applyPlaneDepth" : "applyPlaneDepth_NO_LEASE");
		return mockDepthOnlyResult;
	}
	void clearConsoleVram(uint32_t) {
		++clearConsoleCalls;
		trace_push("clearConsole");
	}
	bool applyHardwareModeLocked(const rdna4edidmodes::DetailedTiming &, bool, GarnetDriver *,
	                             bool deferPostModePolicy = false, int32_t targetDepth = -1) {
		lastApplyDeferredPolicy = deferPostModePolicy;
		lastPlaneDepth = targetDepth;
		trace_push(gDisplayLeaseHeld ? "applyMode" : "applyMode_NO_LEASE");
		return mockApplyResult;
	}
	void reprogramCursorAfterModesetLocked(GarnetDriver *) {
		IOLockLock(fCursorLock);
		fCursorNeedsProgram = false;
		trace_push("cursorReprogram");
		IOLockUnlock(fCursorLock);
	}
	void onDriverReady(GarnetDriver *);
	IOReturn setDisplayMode(IODisplayModeID, IOIndex);
	rdna4fams2rt::RuntimeState fFams2State {};
	rdna4pwr::Fams2ModeProof mockFams2Proof {};
	uint32_t mockDet0Bytes = rdna4pwr::kDet0ExpandedBytes;
	unsigned fams2DisarmCalls = 0u;
	unsigned fams2WakeResetCalls = 0u;
	unsigned fams2SystemTransitionDisarms = 0u;
	rdna4fams2rt::DisarmReason lastDisarmReason = rdna4fams2rt::DisarmReason::Modeset;
	bool lastDisarmSmuWasFree = false;
	bool lastDisarmDriverPinned = false;
	rdna4pwr::Fams2ModeProof currentFams2ProofLocked() const {
		auto p = mockFams2Proof;
		if (fUclkUnpinTripped) p.underflowLatched = true;
		return p;
	}
	uint32_t currentDet0BytesLocked() const { return mockDet0Bytes; }
	void resetFams2AfterWakeLocked() {
		++fams2WakeResetCalls;
		mockFams2Proof.configCompleted = false;
		mockFams2Proof.mallProgrammed = false;
	}
	void disarmFams2Locked(GarnetDriver *driver, const rdna4det::Hw *,
	                       rdna4fams2rt::DisarmReason reason, bool) {
		++fams2DisarmCalls;
		trace_push("fams2Disarm");
		lastDisarmReason = reason;
		lastDisarmSmuWasFree = !amdgpu::gSmuSeqHeld;
		lastDisarmDriverPinned = driver && driver->dev.pinned;
		mockFams2Proof.configCompleted = false;
		mockFams2Proof.mallProgrammed = false;
		if (reason == rdna4fams2rt::DisarmReason::Underflow) mockFams2Proof.underflowLatched = true;
	}
	void disarmFams2ForSystemTransitionLocked() {
		++fams2SystemTransitionDisarms;
	}
	uint64_t getRegistryEntryID() const { return 22; }
	void updateUclkPolicyLocked(GarnetDriver *, const rdna4det::Hw &, uint32_t, uint32_t, uint32_t, uint32_t,
	                            uint64_t, bool);
	uint64_t acquireUclkWatchLeaseLocked(GarnetDriver *);
	bool pinUclkForModesetLocked(GarnetDriver *, bool systemWake = false);
	void onSystemWake(GarnetDriver *);
	void drainSystemTransitions();
	bool applyDpmsLocked(bool wantOn, GarnetDriver *driver, bool systemWake) {
		if (!wantOn || !pinUclkForModesetLocked(driver, systemWake)) return false;
		++wakeRetrains;
		fDpmsOff = false;
		return true;
	}
	void optimizeDet0AndUclkLocked(GarnetDriver *driver) {
		trace_push("optimizeDet0");
		MmioAccess mmio{&optc};
		const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		updateUclkPolicyLocked(driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
	}
	void scheduleUclkWatchdogLocked();
	void syncUclkWatchdog();
	void teardownUclkWatchdog();
	static void onUclkWatchdog(OSObject *, IOTimerEventSource *);
	void fireUclkWatchdog() {
		std::unique_lock<std::recursive_mutex> gate(uclkWorkLoop.gate);
		if (uclkTimer.enabled && uclkTimer.scheduled) {
			uclkTimer.scheduled = false;
			onUclkWatchdog(this, &uclkTimer);
		}
	}
	bool ensureVblTimer() { return timerAvailable; }
	unsigned vblPeriodUs() const { return 16667; }
	uint64_t vblNowNs() const { return fakeNowNs; }
	bool vblHwActive() const { return hwVblAvailable && __atomic_load_n(&fVblHwArmed, __ATOMIC_ACQUIRE); }
	uint32_t vblInitialTimeoutUs() const;
	void onHardwareVbl(uint32_t otg);
	void syncHardwareVbl(bool want) {
		++hwSyncCalls;
		trace_push(want ? "vblArm" : "vblDisarm");
		__atomic_store_n(&fVblHwArmed, want && hwVblAvailable && !fStopping, __ATOMIC_RELEASE);
	}
	void recoverHardwareVblAckIfNeeded() {
		++ackRecoverCalls;
	}
	void vblDispatchEnter() { dispatchHeld = true; }
	void vblDispatchExit() { dispatchHeld = false; }
	void vblDispatchDrain() {
		++drainCalls;
		trace_push("vblDrain");
		// Re-entrant unregisterInside runs while dispatchHeld == true without deadlocking.
	}
	static void vblRetainTarget(OSObject *t) { if (t) t->retain(); }
	static void vblReleaseTarget(OSObject *t) { if (t) t->release(); }
	static void onVblTimer(OSObject *, IOTimerEventSource *);
	IOReturn registerForInterruptType(IOSelect, IOFBInterruptProc, OSObject *, void *, void **);
	IOReturn unregisterInterrupt(void *);
	IOReturn setInterruptState(void *, UInt32);
	void fire() {
		if (timer.enabled && timer.scheduled) {
			timer.scheduled = false;
			onVblTimer(this, &timer);
		}
	}
};

enum : UInt32 {
	kIOMessageCanSystemSleep, kIOMessageSystemWillSleep, kIOMessageSystemWillPowerOff,
	kIOMessageSystemWillRestart, kIOMessageSystemWillNotSleep, kIOMessageSystemWillPowerOn,
	kIOMessageSystemHasPoweredOn,
};
struct WakeTransition {
	std::mutex mutex;
	std::condition_variable changed;
	unsigned sequence = 0, reachedAux = 0, readAux = 0, systemAck = 0;
	bool reachedDrain = false;
	bool pauseWakeDispatch = false, pausedWakeDispatch = false, releaseWakeDispatch = false;
	template<class Predicate> void wait(std::unique_lock<std::mutex> &lock, Predicate predicate) {
		if (!changed.wait_for(lock, std::chrono::seconds(5), predicate)) std::abort();
	}
};
static WakeTransition *wakeTransition = nullptr;
static AMDGarnetPrimaryFramebuffer *activePrimary = nullptr;
static AMDGarnetPrimaryFramebuffer *retain_primary_fb() {
	if (wakeTransition && wakeTransition->pauseWakeDispatch) {
		auto &transition = *wakeTransition;
		std::unique_lock<std::mutex> lock(transition.mutex);
		if (!transition.pausedWakeDispatch) {
			transition.pausedWakeDispatch = true;
			transition.changed.notify_all();
			transition.wait(lock, [&] { return transition.releaseWakeDispatch; });
		}
	}
	if (activePrimary) activePrimary->retain();
	return activePrimary;
}
static IOReturn acknowledgeSleepWakeNotification(void *argument) {
	auto &transition = *static_cast<WakeTransition *>(argument);
	std::lock_guard<std::mutex> lock(transition.mutex);
	transition.systemAck = ++transition.sequence;
	transition.changed.notify_all();
	return kIOReturnSuccess;
}

static void garnet_primary_fb_notify_sleep(GarnetDriver *, bool) {}
static unsigned disarmForSleepCalls = 0;
static bool disarmForSleepOrderOk = false;
static void garnet_primary_fb_disarm_fams2_for_sleep(GarnetDriver *);
namespace rdna4dcn {
static unsigned dmubSuspendCalls = 0;
static bool dmubSuspendedBeforeSmu = false;
static void dmubHandoffSuspend() {
	++dmubSuspendCalls;
	dmubSuspendedBeforeSmu = gBringup.smu.postWake && (!wakeTransition || wakeTransition->systemAck == 0);
}
static void autoSecondarySuspendForS3(GarnetDriver *) {}
static void autoSecondaryResumeFromS3(GarnetDriver *) {}
}

#include "primary_vbl_actual.inc"

static void garnet_primary_fb_disarm_fams2_for_sleep(GarnetDriver *) {
	++disarmForSleepCalls;
	disarmForSleepOrderOk = system_display_transitions_blocked() &&
	                        rdna4dcn::dmubSuspendCalls == 0u &&
	                        gBringup.smu.postWake &&
	                        (!wakeTransition || wakeTransition->systemAck == 0u);
}

namespace {
int checks = 0;
int failures = 0;
void expect(bool condition, const char *message) {
	++checks;
	if (!condition) {
		++failures;
		std::printf("FAIL: %s\n", message);
	}
}
struct CallbackState {
	AMDGarnetPrimaryFramebuffer *framebuffer;
	OSObject *target;
	void *interrupt = nullptr;
	unsigned calls = 0;
	bool disableInside = false;
	bool unregisterInside = false;
};
void callback(OSObject *target, void *reference) {
	auto *state = static_cast<CallbackState *>(reference);
	expect(target == state->target, "callback receives its registered target");
	expect(!state->framebuffer->lock.held, "callback runs outside the registration lock");
	++state->calls;
	if (state->disableInside) state->framebuffer->setInterruptState(state->interrupt, 0);
	if (state->unregisterInside) state->framebuffer->unregisterInterrupt(state->interrupt);
}

void lateUclkUnderflow() {
	GarnetDriver driver;
	fakeDriver = &driver;
	AMDGarnetPrimaryFramebuffer fb;
	MmioAccess mmio{&fb.optc};
	const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
	IOLockLock(fb.fDpmsLock);
	fb.updateUclkPolicyLocked(&driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
	IOLockUnlock(fb.fDpmsLock);
	fb.syncUclkWatchdog();
	expect(!driver.dev.pinned && fb.optc.elapsedUs == 250000u && fb.uclkTimer.scheduled &&
	       !fb.uclkTimer.setTimeoutSawForbiddenLock,
	       "clean 250ms trial allows legacy UCLK unpin and arms watchdog outside fDpmsLock");
	fb.optc.elapsedUs = 251000u;
	fb.optc.value = rdna4det::kOptcUnderflowMask;
	driver.dev.failPin = true;
	fb.fireUclkWatchdog();
	expect(!driver.dev.pinned && fb.fUclkUnpinTripped && fb.uclkTimer.scheduled &&
	       !fb.uclkTimer.setTimeoutSawForbiddenLock,
	       "failed first recovery leaves the floor unknown and schedules a bounded retry");
	driver.dev.failPin = false;
	fb.fireUclkWatchdog();
	expect(driver.dev.pinned && fb.fUclkUnpinTripped && !fb.uclkTimer.scheduled,
	       "same-owner OPTC0 underflow after 250ms restores and latches the UCLK floor");
	fakeDriver = nullptr;
}

void lostUclkObservation() {
	// 1. Transient lease contention (<20 ticks = <1 s) defers without tripping underflow or pinning UCLK.
	{
		GarnetDriver driver;
		fakeDriver = &driver;
		AMDGarnetPrimaryFramebuffer fb;
		fb.mockFams2Proof = {true, true, true, true, true, rdna4pwr::kFams21Version, 5u, 5u, false};
		MmioAccess mmio{&fb.optc};
		const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		IOLockLock(fb.fDpmsLock);
		fb.updateUclkPolicyLocked(&driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
		IOLockUnlock(fb.fDpmsLock);
		fb.syncUclkWatchdog();
		const auto reads = fb.optc.reads;
		driver.contended = true;
		for (unsigned tick = 0; tick < 19u; ++tick) {
			fb.fireUclkWatchdog();
		}
		expect(!fb.fUclkUnpinTripped && !fb.fUclkLeasePinPending && fb.fUclkWatchLeaseMisses == 19u &&
		       fb.uclkTimer.scheduled && !driver.dev.pins && !driver.dev.pinned &&
		       fb.optc.reads == reads && fb.fams2DisarmCalls == 0u &&
		       !fb.mockFams2Proof.underflowLatched && !fb.fFams2State.underflowLatched,
		       "transient lease contention (<20 ticks) defers without touching OPTC/UCLK or latching underflow");
		// Once lease clears, miss counter resets and clean OPTC probe keeps UCLK unpinned.
		driver.contended = false;
		fb.fireUclkWatchdog();
		expect(!fb.fUclkUnpinTripped && fb.fUclkWatchLeaseMisses == 0u && fb.uclkTimer.scheduled &&
		       !driver.dev.pins && !driver.dev.pinned && fb.optc.reads == reads + 1u &&
		       fb.fams2DisarmCalls == 0u && !fb.mockFams2Proof.underflowLatched,
		       "clearing transient lease contention resets misses and resumes clean OPTC monitoring");
		fakeDriver = nullptr;
	}

	// 2. Sustained lease contention (>=20 ticks = 1 s) pins UCLK and disarms with non-sticky LeaseContention.
	{
		GarnetDriver driver;
		fakeDriver = &driver;
		AMDGarnetPrimaryFramebuffer fb;
		fb.mockFams2Proof = {true, true, true, true, true, rdna4pwr::kFams21Version, 5u, 5u, false};
		MmioAccess mmio{&fb.optc};
		const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		IOLockLock(fb.fDpmsLock);
		fb.updateUclkPolicyLocked(&driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
		IOLockUnlock(fb.fDpmsLock);
		fb.syncUclkWatchdog();
		const auto reads = fb.optc.reads;
		driver.contended = true;
		for (unsigned tick = 0; tick < 20u; ++tick) {
			fb.fireUclkWatchdog();
		}
		expect(driver.dev.pins == 1u && driver.dev.pinned && !fb.uclkTimer.scheduled &&
		       fb.optc.reads == reads && !fb.fUclkUnpinTripped && !fb.fUclkLeasePinPending &&
		       fb.fams2DisarmCalls == 1u &&
		       fb.lastDisarmReason == rdna4fams2rt::DisarmReason::LeaseContention &&
		       fb.lastDisarmSmuWasFree && fb.lastDisarmDriverPinned &&
		       !fb.mockFams2Proof.underflowLatched && !fb.fFams2State.underflowLatched,
		       "sustained lease contention (20 ticks) pins UCLK and disarms with LeaseContention without latching underflow");
		fakeDriver = nullptr;
	}

	// 3. Sustained lease contention with failing UCLK pin retries at most 3 times without relabelling or latching underflow.
	{
		GarnetDriver driver;
		fakeDriver = &driver;
		AMDGarnetPrimaryFramebuffer fb;
		MmioAccess mmio{&fb.optc};
		const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		IOLockLock(fb.fDpmsLock);
		fb.updateUclkPolicyLocked(&driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
		IOLockUnlock(fb.fDpmsLock);
		fb.syncUclkWatchdog();
		const auto reads = fb.optc.reads;
		driver.contended = true;
		driver.dev.failPin = true;
		for (unsigned tick = 0; tick < 20u; ++tick) fb.fireUclkWatchdog();
		expect(driver.dev.pins == 1u && !driver.dev.pinned && fb.fUclkLeasePinPending &&
		       !fb.fUclkUnpinTripped && fb.uclkTimer.scheduled && fb.optc.reads == reads,
		       "first failed pin on sustained contention schedules bounded retry without touching OPTC");
		driver.contended = false;
		for (unsigned attempt = 0; attempt < 4u; ++attempt) fb.fireUclkWatchdog();
		expect(driver.dev.pins == 3u && !driver.dev.pinned && !fb.uclkTimer.scheduled &&
		       fb.optc.reads == reads && !fb.fUclkUnpinTripped &&
		       fb.fams2DisarmCalls == 1u &&
		       fb.lastDisarmReason == rdna4fams2rt::DisarmReason::LeaseContention &&
		       !fb.mockFams2Proof.underflowLatched && !fb.fFams2State.underflowLatched,
		       "sustained-contention pin retry stops at 3 attempts without relabelling floor or latching underflow");
		fakeDriver = nullptr;
	}
}

void staleUclkWatchdog() {
	GarnetDriver driver;
	fakeDriver = &driver;
	AMDGarnetPrimaryFramebuffer fb;
	MmioAccess mmio{&fb.optc};
	const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
	IOLockLock(fb.fDpmsLock);
	fb.updateUclkPolicyLocked(&driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
	IOLockUnlock(fb.fDpmsLock);
	fb.syncUclkWatchdog();
	const auto reads = fb.optc.reads;
	driver.bringup.smu.sleepPending = true;
	fb.fireUclkWatchdog();
	expect(!driver.dev.pins && fb.optc.reads == reads && fb.uclkTimer.scheduled,
	       "sleep-pending callback defers without dropping monitoring if sleep is cancelled");
	driver.bringup.smu.sleepPending = false;
	++fb.fUclkWatchGeneration;
	fb.fireUclkWatchdog();
	expect(!driver.dev.pins && fb.optc.reads == reads && !fb.uclkTimer.scheduled,
	       "prior modeset callback stops without sampling the next generation");
	fakeDriver = nullptr;
}

void uclkWatchdogTeardownAndFailClosed() {
	GarnetDriver driver;
	fakeDriver = &driver;

	// Missing watchdog timer must fail closed and refuse to unpin UCLK.
	{
		AMDGarnetPrimaryFramebuffer noTimerFb;
		noTimerFb.fUclkTimerReady = 0u;
		noTimerFb.fUclkTimer = nullptr;
		noTimerFb.fUclkWorkLoop = nullptr;
		MmioAccess mmio{&noTimerFb.optc};
		const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		IOLockLock(noTimerFb.fDpmsLock);
		noTimerFb.updateUclkPolicyLocked(&driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
		IOLockUnlock(noTimerFb.fDpmsLock);
		noTimerFb.syncUclkWatchdog();
		expect(driver.dev.pinned && driver.dev.unpins == 0u,
		       "missing UCLK watchdog refuses to unpin UCLK");
	}

	// Concurrent in-flight watchdog callback + teardownUclkWatchdog drains cleanly without deadlock.
	{
		AMDGarnetPrimaryFramebuffer fb;
		MmioAccess mmio{&fb.optc};
		const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		IOLockLock(fb.fDpmsLock);
		fb.updateUclkPolicyLocked(&driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
		IOLockUnlock(fb.fDpmsLock);
		fb.syncUclkWatchdog();
		expect(fb.uclkTimer.scheduled && fb.uclkTimer.periodMs == 50u,
		       "UCLK watchdog arms at 50 ms cadence");

		std::mutex m;
		std::condition_variable cv;
		bool inCallback = false;
		bool releaseCallback = false;
		static std::mutex *sM = nullptr;
		static std::condition_variable *sCv = nullptr;
		static bool *sIn = nullptr;
		static bool *sRel = nullptr;
		sM = &m; sCv = &cv; sIn = &inCallback; sRel = &releaseCallback;
		fb.optc.reads = 0;
		fb.optc.beforeFirstRead = [] {
			std::unique_lock<std::mutex> lk(*sM);
			*sIn = true;
			sCv->notify_all();
			if (!sCv->wait_for(lk, std::chrono::seconds(5), [] { return *sRel; })) std::abort();
		};

		std::thread cbThread([&] { fb.fireUclkWatchdog(); });
		{
			std::unique_lock<std::mutex> lk(m);
			if (!cv.wait_for(lk, std::chrono::seconds(5), [&] { return inCallback; })) std::abort();
		}

		std::atomic<bool> teardownDone{false};
		std::thread stopThread([&] {
			__atomic_store_n(&fb.fStopping, true, __ATOMIC_RELEASE);
			IOLockLock(fb.fDpmsLock);
			++fb.fUclkWatchGeneration;
			fb.fUclkWatchNeedsArm = false;
			IOLockUnlock(fb.fDpmsLock);
			fb.teardownUclkWatchdog();
			teardownDone.store(true, std::memory_order_release);
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		expect(!teardownDone.load(std::memory_order_acquire),
		       "teardownUclkWatchdog waits for in-flight watchdog callback to finish");
		{
			std::lock_guard<std::mutex> lk(m);
			releaseCallback = true;
			cv.notify_all();
		}
		cbThread.join();
		stopThread.join();
		fb.optc.beforeFirstRead = nullptr;
		expect(teardownDone.load(std::memory_order_acquire) &&
		       !fb.fUclkTimer && !fb.fUclkWorkLoop && !fb.fUclkTimerReady &&
		       !fb.uclkTimer.enabled && !fb.uclkTimer.scheduled &&
		       fb.uclkWorkLoop.removedCount == 1u &&
		       !fb.uclkTimer.setTimeoutSawForbiddenLock,
		       "teardownUclkWatchdog disables, cancels, removes timer and prevents post-stop rearm");
		// Post-teardown syncUclkWatchdog and teardownUclkWatchdog are safe idempotent no-ops.
		fb.syncUclkWatchdog();
		fb.teardownUclkWatchdog();
		expect(!fb.uclkTimer.scheduled, "post-teardown syncUclkWatchdog cannot rearm timer");
	}
	fakeDriver = nullptr;
}

void sleepingUclkPolicy() {
	GarnetDriver driver;
	driver.bringup.smu.sleepPending = true;
	AMDGarnetPrimaryFramebuffer fb;
	using Floor = AMDGarnetPrimaryFramebuffer::UclkFloor;
	fb.fUclkFloor = Floor::Unmanaged;
	MmioAccess mmio{&fb.optc};
	const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
	IOLockLock(fb.fDpmsLock);
	fb.updateUclkPolicyLocked(&driver, hw, 3840u, 4000u, 2160u, 2222u, 533250000u, false);
	expect(!driver.dev.pins && !fb.optc.reads, "sleep-pending device performs no UCLK or OPTC operation");
	driver.bringup.smu.wakeUnverified = true;
	expect(fb.pinUclkForModesetLocked(&driver), "unmanaged mode without forced pin adds no UCLK wake requirement");
	fb.fUclkFloor = Floor::MayBeLowered;
	expect(!fb.pinUclkForModesetLocked(&driver) && !driver.dev.pins,
	       "S3 resume without PMFW proof cannot relight DP when the previous UCLK floor may be lowered");
	fb.fUclkFloor = Floor::Unmanaged;
	fb.fUclkForcePin = true;
	expect(!fb.pinUclkForModesetLocked(&driver) && !driver.dev.pins,
	       "S3 resume without PMFW proof also blocks a forced-pin DP wake");
	driver.bringup.smu = {};
	++driver.generation;
	expect(!fb.pinUclkForModesetLocked(&driver) && !driver.dev.pins,
	       "awake device with a stale canonical generation performs no pre-modeset pin");
	IOLockUnlock(fb.fDpmsLock);
}

void displayOnlyWake() {
	using Floor = AMDGarnetPrimaryFramebuffer::UclkFloor;
	GarnetDriver driver;
	driver.dev.graphicsQuarantined = true;
	driver.dev.pinned = false;
	driver.bringup.smu = {true, true, true};
	AMDGarnetPrimaryFramebuffer fb;
	fb.fDpmsOff = true;
	fb.fUclkFloor = Floor::MayBeLowered;
	fb.onSystemWake(&driver);
	expect(!fb.fDpmsOff && fb.wakeRetrains == 1 && driver.bringup.smu.wakePins == 1 && driver.dev.pinned,
	       "a fresh display-only wake pin permits the DPMS-off path to retrain once");
	expect(driver.dev.graphicsPowerQuarantined() && !driver.dev.pins && !driver.dev.unpins,
	       "display wake does not release graphics quarantine or enter the ordinary UCLK policy");

	driver.bringup.smu.postWake = false;
	driver.dev.pinned = false;
	fb.fDpmsOff = true;
	fb.onSystemWake(&driver);
	expect(fb.fDpmsOff && fb.wakeRetrains == 1 && driver.bringup.smu.wakePins == 1 && !driver.dev.pinned,
	       "a callback during the next pending sleep cannot reuse the old floor for DP wake");

	driver.bringup.smu.postWake = true;
	fb.onSystemWake(&driver);
	expect(!fb.fDpmsOff && fb.wakeRetrains == 2 && driver.bringup.smu.wakePins == 2 && driver.dev.pinned,
	       "the next real postwake window needs its own fresh hardware floor confirmation");

	for (unsigned refusal = 0; refusal < 5; ++refusal) {
		GarnetDriver denied;
		denied.dev.graphicsQuarantined = true;
		denied.bringup.smu = {true, true, true};
		if (refusal == 0) denied.wakePciReady = false;
		if (refusal == 1) denied.bringup.smuVersion = 0;
		if (refusal == 2) ++denied.generation;
		if (refusal == 3) denied.dev.failPin = true;
		if (refusal == 4) denied.bringup.smuVersion ^= 1u;
		AMDGarnetPrimaryFramebuffer visible;
		visible.onSystemWake(&denied);
		expect(!visible.optc.maps && denied.bringup.smu.wakePins == (refusal >= 3 ? 1u : 0u),
		       "visible display leaves AUX untouched unless ownership, PCI, boot version and hard ACK are valid");
	}

	GarnetDriver allowed;
	allowed.dev.graphicsQuarantined = true;
	allowed.bringup.smu = {true, true, true};
	AMDGarnetPrimaryFramebuffer visible;
	visible.onSystemWake(&allowed);
	expect(visible.optc.maps == 1u && allowed.bringup.smu.wakePins == 1u,
	       "visible display restores AUX only after fresh hard ACK");
	GarnetDriver legacy;
	legacy.bringup.smu = {true, true, false};
	AMDGarnetPrimaryFramebuffer unmanaged;
	unmanaged.fUclkFloor = Floor::Unmanaged;
	unmanaged.onSystemWake(&legacy);
	expect(unmanaged.optc.maps == 1u && !legacy.bringup.smu.wakePins && !legacy.dev.pins,
	       "never-managed display keeps legacy wake without PMFW commands");
}
}

static void wakeSleepAcknowledgement() {
	for (const auto shutdown : {false, true}) {
		AMDGarnetPrimaryFramebuffer fb;
		GarnetDriver driver;
		driver.dev.graphicsQuarantined = true;
		driver.bringup.smu = {true, true, true};
		gBringup.smu = driver.bringup.smu;
		WakeTransition transition;
		wakeTransition = &transition;
		activePrimary = &fb;
		garnet_primary_fb_resume_system_transitions();
		fb.optc.beforeFirstRead = [] {
			auto &state = *wakeTransition;
			std::unique_lock<std::mutex> lock(state.mutex);
			state.reachedAux = ++state.sequence;
			state.changed.notify_all();
			state.wait(lock, [&] { return state.reachedDrain || state.systemAck; });
			state.readAux = ++state.sequence;
		};
		std::thread wake([&] { fb.onSystemWake(&driver); });
		{
			std::unique_lock<std::mutex> lock(transition.mutex);
			transition.wait(lock, [&] { return transition.reachedAux != 0; });
		}
		fb.dpmsLock.beforeLock = [] {
			auto &state = *wakeTransition;
			std::lock_guard<std::mutex> lock(state.mutex);
			state.reachedDrain = gBringup.smu.sleepPending && !gBringup.smu.postWake;
			state.changed.notify_all();
		};
		const unsigned secDrainsBefore = secondaryDrainCalls;
		disarmForSleepCalls = 0;
		disarmForSleepOrderOk = false;
		rdna4dcn::dmubSuspendCalls = 0;
		rdna4dcn::dmubSuspendedBeforeSmu = false;
		amdgpu::vcn5::quiescedBeforeSmu = false;
		amdgpu::idleDpmStopCalls = 0;
		amdgpu::teardownUnclampCalls = 0;
		amdgpu::unclampedBeforeSmu = false;
		std::thread sleep([&] {
			GarnetDriver::sleepWakeCallback(&driver, nullptr,
			    shutdown ? kIOMessageSystemWillPowerOff : kIOMessageSystemWillSleep, nullptr, &transition, 0);
		});
		sleep.join();
		wake.join();
		std::printf("%s: reached AUX=%u; AUX read=%u; system ACK=%u\n",
		            shutdown ? "Shutdown" : "WillSleep", transition.reachedAux, transition.readAux, transition.systemAck);
		expect(driver.bringup.smu.wakePins == 1 && transition.readAux < transition.systemAck &&
		       secondaryDrainCalls == secDrainsBefore + 1u,
		       "sleep/shutdown ACK drains secondary DPMS and follows an already-admitted wake's AUX read");
		expect(disarmForSleepCalls == 1 && disarmForSleepOrderOk,
		       "sleep/shutdown blocks transitions and disarms primary FAMS2/SubVP before DMUB suspend and SMU event");
		expect(rdna4dcn::dmubSuspendCalls == 1 && rdna4dcn::dmubSuspendedBeforeSmu,
		       "DAL DMUB CW4 ring suspends and drains before SMU sleep/shutdown event and ACK");
		expect(amdgpu::vcn5::quiescedBeforeSmu, "VCN quiesces before the SMU sleep/shutdown event");
		if (shutdown) {
			expect(amdgpu::idleDpmStopCalls == 1u && amdgpu::teardownUnclampCalls == 0u,
			       "quarantined shutdown stops idle-dpm without touching SMU unclamp");
		}
		fb.dpmsLock.beforeLock = nullptr;
		const auto maps = fb.optc.maps;
		fb.fUclkFloor = AMDGarnetPrimaryFramebuffer::UclkFloor::Unmanaged;
		fb.onSystemWake(&driver);
		expect(fb.optc.maps == maps, "closed sleep admission also blocks a new unmanaged AUX path");
		gBringup.smu.wakeUnverified = false;
		GarnetDriver::sleepWakeCallback(&driver, nullptr, kIOMessageSystemWillNotSleep, nullptr, nullptr, 0);
		fb.onSystemWake(&driver);
		if (shutdown) {
			expect(fb.optc.maps == maps, "late cancellation cannot reopen shutdown admission");
		} else {
			expect(fb.optc.maps == maps + 1, "a genuine successful sleep cancellation reopens admission");
		}
		activePrimary = nullptr;
		wakeTransition = nullptr;
		gSystemDisplayShutdown = false;
		garnet_primary_fb_resume_system_transitions();
	}

	// Non-quarantined warm restart must stop idle-dpm and unclamp GFXCLK before SMU shutdown event.
	{
		GarnetDriver driver;
		driver.dev.smuOnline = true;
		driver.dev.graphicsQuarantined = false;
		driver.bringup.smu = {false, false, true};
		gBringup.smu = driver.bringup.smu;
		WakeTransition transition;
		wakeTransition = &transition;
		amdgpu::idleDpmStopCalls = 0;
		amdgpu::teardownUnclampCalls = 0;
		amdgpu::unclampedBeforeSmu = false;
		GarnetDriver::sleepWakeCallback(&driver, nullptr, kIOMessageSystemWillRestart, nullptr, &transition, 0);
		expect(amdgpu::idleDpmStopCalls == 1u && amdgpu::teardownUnclampCalls == 1u &&
		       amdgpu::unclampedBeforeSmu,
		       "warm restart stops idle-dpm and unclamps GFXCLK before SMU shutdown event");
		wakeTransition = nullptr;
		gSystemDisplayShutdown = false;
		garnet_primary_fb_resume_system_transitions();
	}
}

static void staleSystemWakeDispatch() {
	AMDGarnetPrimaryFramebuffer fb;
	GarnetDriver driver;
	driver.bringup.smu = {true, true, true};
	gBringup.smu = driver.bringup.smu;
	WakeTransition transition;
	transition.pauseWakeDispatch = true;
	wakeTransition = &transition;
	activePrimary = &fb;
	std::thread wake([&] {
		GarnetDriver::sleepWakeCallback(&driver, nullptr, kIOMessageSystemHasPoweredOn, nullptr, nullptr, 0);
	});
	{
		std::unique_lock<std::mutex> lock(transition.mutex);
		transition.wait(lock, [&] { return transition.pausedWakeDispatch; });
	}
	GarnetDriver::sleepWakeCallback(&driver, nullptr, kIOMessageSystemWillSleep, nullptr, &transition, 0);
	{
		std::lock_guard<std::mutex> lock(transition.mutex);
		transition.releaseWakeDispatch = true;
		transition.changed.notify_all();
	}
	wake.join();
	expect(transition.systemAck && !fb.optc.maps && !driver.bringup.smu.wakePins,
	       "an older HasPoweredOn delayed before framebuffer dispatch cannot cross a new sleep ACK");
	activePrimary = nullptr;
	wakeTransition = nullptr;
	garnet_primary_fb_resume_system_transitions();
}

void fams2DscUnlockAndUnderflowCircuitBreaker() {
	struct ShortVblankDscCase {
		uint32_t otg;
		uint32_t hActive, hTotal, vActive, vTotal;
		uint64_t pixelClockHz;
	};
	const ShortVblankDscCase cases[] = {
		{ 0u, 2560u, 2720u, 1440u, 1525u, 995500000ULL },
		{ 1u, 3440u, 3600u, 1440u, 1495u, 941850000ULL },
		{ 2u, 3840u, 4000u, 2160u, 2222u, 1279872000ULL },
	};

	for (const auto &tc : cases) {
		GarnetDriver driver;
		fakeDriver = &driver;
		AMDGarnetPrimaryFramebuffer fb;
		fb.fActiveOutput.otg = tc.otg;
		MmioAccess mmio{&fb.optc};
		const rdna4det::Hw hw{&mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		const uint32_t expectedOptcOff = rdna4det::kSeg2Optc0Global + tc.otg * rdna4det::kSeg2OdmStride;

		// Without valid Fams2ModeProof, short-VBLANK DSC modes keep UCLK pinned.
		IOLockLock(fb.fDpmsLock);
		fb.updateUclkPolicyLocked(&driver, hw, tc.hActive, tc.hTotal, tc.vActive, tc.vTotal, tc.pixelClockHz, true);
		IOLockUnlock(fb.fDpmsLock);
		expect(driver.dev.pinned && driver.dev.unpins == 0u,
		       "short-VBLANK DSC mode stays pinned without valid FAMS2 proof");

		// With valid generation-bound Fams2ModeProof, short-VBLANK DSC unlocks UCLK and arms active OTG watchdog.
		fb.mockFams2Proof = {true, true, true, true, true, rdna4pwr::kFams21Version, 5u, 5u, false};
		fb.mockDet0Bytes = 10u * 65536u;
		IOLockLock(fb.fDpmsLock);
		fb.updateUclkPolicyLocked(&driver, hw, tc.hActive, tc.hTotal, tc.vActive, tc.vTotal, tc.pixelClockHz, true);
		IOLockUnlock(fb.fDpmsLock);
		fb.syncUclkWatchdog();
		expect(!driver.dev.pinned && driver.dev.unpins == 1u && fb.uclkTimer.scheduled &&
		       !fb.uclkTimer.setTimeoutSawForbiddenLock &&
		       fb.fams2DisarmCalls == 0u && fb.optc.lastOffset == expectedOptcOff,
		       "valid FAMS2 proof unlocks UCLK on short-VBLANK DSC mode and probes active OTG OPTC");

		// Late active-OTG underflow re-pins UCLK first, releases SmuSeq, then disarms FAMS2 and latches sticky.
		fb.optc.lastOffset = 0u;
		fb.optc.value = rdna4det::kOptcUnderflowMask;
		fb.fireUclkWatchdog();
		expect(driver.dev.pinned && fb.fUclkUnpinTripped && fb.fams2DisarmCalls == 1u &&
		       fb.optc.lastOffset == expectedOptcOff &&
		       fb.lastDisarmReason == rdna4fams2rt::DisarmReason::Underflow &&
		       fb.lastDisarmSmuWasFree && fb.lastDisarmDriverPinned,
		       "late active-OTG underflow pins UCLK before releasing SmuSeq and disarming FAMS2");

		// Subsequent policy call stays pinned once underflow is latched.
		fb.optc.value = 0u;
		fb.mockFams2Proof = {true, true, true, true, true, rdna4pwr::kFams21Version, 6u, 6u, false};
		IOLockLock(fb.fDpmsLock);
		fb.updateUclkPolicyLocked(&driver, hw, tc.hActive, tc.hTotal, tc.vActive, tc.vTotal, tc.pixelClockHz, true);
		IOLockUnlock(fb.fDpmsLock);
		expect(driver.dev.pinned && driver.dev.unpins == 1u,
		       "latched active-OTG underflow blocks re-unpinning UCLK");

		// Immediate 250ms trial underflow also pins UCLK, drops SmuSeq, and disarms FAMS2.
		AMDGarnetPrimaryFramebuffer trialFb;
		trialFb.fActiveOutput.otg = tc.otg;
		trialFb.mockFams2Proof = {true, true, true, true, true, rdna4pwr::kFams21Version, 9u, 9u, false};
		trialFb.optc.underflowDuringDwell = true;
		MmioAccess trialMmio{&trialFb.optc};
		const rdna4det::Hw trialHw{&trialMmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		IOLockLock(trialFb.fDpmsLock);
		trialFb.updateUclkPolicyLocked(&driver, trialHw, tc.hActive, tc.hTotal, tc.vActive, tc.vTotal, tc.pixelClockHz, true);
		IOLockUnlock(trialFb.fDpmsLock);
		expect(driver.dev.pinned && trialFb.fUclkUnpinTripped && trialFb.fams2DisarmCalls == 1u &&
		       trialFb.optc.lastOffset == expectedOptcOff &&
		       trialFb.lastDisarmReason == rdna4fams2rt::DisarmReason::Underflow &&
		       trialFb.lastDisarmSmuWasFree && trialFb.lastDisarmDriverPinned,
		       "250ms trial underflow on active OTG pins UCLK before disarming FAMS2 outside SmuSeq");
		// Blocked system transitions prevent UCLK unpinning even with valid FAMS2 proof.
		AMDGarnetPrimaryFramebuffer blockedFb;
		blockedFb.fActiveOutput.otg = tc.otg;
		blockedFb.mockFams2Proof = {true, true, true, true, true, rdna4pwr::kFams21Version, 10u, 10u, false};
		MmioAccess blockedMmio{&blockedFb.optc};
		const rdna4det::Hw blockedHw{&blockedMmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		garnet_primary_fb_block_system_transitions(false);
		const unsigned unpinsBeforeBlocked = driver.dev.unpins;
		IOLockLock(blockedFb.fDpmsLock);
		blockedFb.updateUclkPolicyLocked(&driver, blockedHw, tc.hActive, tc.hTotal, tc.vActive, tc.vTotal, tc.pixelClockHz, true);
		IOLockUnlock(blockedFb.fDpmsLock);
		garnet_primary_fb_resume_system_transitions();
		expect(driver.dev.unpins == unpinsBeforeBlocked && !blockedFb.optc.reads,
		       "blocked system transitions prevent UCLK policy unpinning");

		// Faulted DAL DMUB while FAMS2 is armed trips UCLK watchdog without waiting for OPTC underflow.
		AMDGarnetPrimaryFramebuffer faultFb;
		faultFb.fActiveOutput.otg = tc.otg;
		faultFb.fFams2State.fams2Armed = true;
		faultFb.mockFams2Proof = {true, true, true, true, true, rdna4pwr::kFams21Version, 11u, 11u, false};
		MmioAccess faultMmio{&faultFb.optc};
		const rdna4det::Hw faultHw{&faultMmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us};
		IOLockLock(faultFb.fDpmsLock);
		faultFb.updateUclkPolicyLocked(&driver, faultHw, tc.hActive, tc.hTotal, tc.vActive, tc.vTotal, tc.pixelClockHz, true);
		IOLockUnlock(faultFb.fDpmsLock);
		faultFb.syncUclkWatchdog();
		rdna4dcn::gMockDalDmubFaulted = true;
		faultFb.fireUclkWatchdog();
		rdna4dcn::gMockDalDmubFaulted = false;
		expect(driver.dev.pinned && faultFb.fUclkUnpinTripped && faultFb.fams2DisarmCalls == 1u &&
		       faultFb.lastDisarmReason == rdna4fams2rt::DisarmReason::Underflow &&
		       faultFb.lastDisarmSmuWasFree && faultFb.lastDisarmDriverPinned,
		       "DAL DMUB fault while FAMS2 is armed trips UCLK watchdog, pins UCLK, and disarms FAMS2");
		fakeDriver = nullptr;
	}
}

int main() {
	wakeSleepAcknowledgement();
	staleSystemWakeDispatch();
	lateUclkUnderflow();
	fams2DscUnlockAndUnderflowCircuitBreaker();
	lostUclkObservation();
	staleUclkWatchdog();
	uclkWatchdogTeardownAndFailClosed();
	sleepingUclkPolicy();
	displayOnlyWake();
	AMDGarnetPrimaryFramebuffer framebuffer;
	OSObject target;
	CallbackState state { &framebuffer, &target };
	expect(framebuffer.registerForInterruptType(kIOFBVBLInterruptType, callback, &target,
	                                           &state, &state.interrupt) == kIOReturnSuccess,
	       "VBL registration succeeds");
	expect(framebuffer.fVblEnabled && framebuffer.timer.enabled && framebuffer.timer.scheduled,
	       "registration enables and schedules the first VBL without a separate enable call");
	framebuffer.fire();
	expect(state.calls == 1, "initial VBL reaches the registered callback");
	expect(framebuffer.timer.scheduled && framebuffer.timer.period == 16667,
	       "VBL callback schedules the next event at the current refresh period");
	framebuffer.fire();
	expect(state.calls == 2, "VBL delivery continues after the first event");
	expect(framebuffer.setInterruptState(state.interrupt, 0) == kIOReturnSuccess,
	       "explicit disable succeeds");
	expect(!framebuffer.timer.enabled && !framebuffer.timer.scheduled,
	       "explicit disable cancels the timer");
	const unsigned beforeDisable = state.calls;
	framebuffer.fire();
	expect(state.calls == beforeDisable, "disabled VBL never invokes the callback");
	expect(framebuffer.setInterruptState(state.interrupt, kEnabledInterruptState) == kIOReturnSuccess,
	       "explicit re-enable succeeds");
	framebuffer.fire();
	expect(state.calls == beforeDisable + 1, "re-enabled VBL resumes callbacks");
	state.disableInside = true;
	framebuffer.fire();
	expect(!framebuffer.timer.scheduled && !framebuffer.fVblEnabled,
	       "a callback may disable itself without being rescheduled");
	state.disableInside = false;
	framebuffer.setInterruptState(state.interrupt, kEnabledInterruptState);
	state.unregisterInside = true;
	framebuffer.fire();
	expect(!framebuffer.timer.scheduled && !framebuffer.fVblProc,
	       "a callback may unregister itself without being rescheduled");
	expect(framebuffer.setInterruptState(state.interrupt, kEnabledInterruptState) == kIOReturnNotReady,
	       "unregistered VBL cannot be re-enabled");
	expect(framebuffer.setInterruptState(&state, kEnabledInterruptState) == kIOReturnBadArgument,
	       "an unrelated interrupt reference is rejected");
	expect(framebuffer.unregisterInterrupt(&state) == kIOReturnBadArgument,
	       "unregister rejects an unrelated reference");
	state.unregisterInside = false;
	framebuffer.registerForInterruptType(kIOFBVBLInterruptType, callback, &target, &state, &state.interrupt);
	framebuffer.fStopping = true;
	const unsigned beforeStop = state.calls;
	framebuffer.fire();
	expect(state.calls == beforeStop && !framebuffer.timer.scheduled,
	       "stopping the framebuffer suppresses and stops VBL delivery");
	AMDGarnetPrimaryFramebuffer rejected;
	void *interrupt = nullptr;
	expect(rejected.registerForInterruptType(0, callback, &target, &state, &interrupt) == kIOReturnUnsupported,
	       "non-VBL interrupt registration remains unsupported");
	expect(rejected.registerForInterruptType(kIOFBVBLInterruptType, nullptr, &target, &state, &interrupt) == kIOReturnBadArgument,
	       "a missing callback is rejected");
	expect(rejected.registerForInterruptType(kIOFBVBLInterruptType, callback, &target, &state, nullptr) == kIOReturnBadArgument,
	       "a missing interrupt-reference output is rejected");
	rejected.timerAvailable = false;
	expect(rejected.registerForInterruptType(kIOFBVBLInterruptType, callback, &target, &state, &interrupt) == kIOReturnNoMemory,
	       "timer setup failure is reported");

	// Stage 3A: hardware VBL mode uses full refresh cadence while cold/stalled,
	// suppresses timer callbacks while HW VBL is fresh, and falls back cleanly on stall.
	AMDGarnetPrimaryFramebuffer hwFb;
	hwFb.hwVblAvailable = true;
	CallbackState hwState { &hwFb, &target };
	expect(hwFb.registerForInterruptType(kIOFBVBLInterruptType, callback, &target,
	                                     &hwState, &hwState.interrupt) == kIOReturnSuccess,
	       "HW VBL registration succeeds");
	expect(hwFb.fVblHwArmed && hwFb.timer.period == 16667u,
	       "cold HW VBL (no IRQ received yet) arms full refresh period instead of 100ms stall");
	hwFb.onHardwareVbl(0u);
	expect(hwState.calls == 1u && hwFb.fVblHwCount == 1u,
	       "hardware VBL delivers callback and stamps fVblLastHwNs");
	hwFb.fakeNowNs += 10000000ULL; // 10 ms < 2 * 16.667 ms
	hwFb.fire();
	expect(hwState.calls == 1u && hwFb.timer.period == rdna4vbl::kWatchdogMinUs,
	       "fresh HW VBL suppresses duplicate timer callback and switches to watchdog cadence");
	hwFb.fakeNowNs += 50000000ULL; // 60 ms >= 2 * 16.667 ms -> HW VBL stalled
	hwFb.fire();
	expect(hwState.calls == 2u && hwFb.timer.period == 16667u && hwFb.ackRecoverCalls == 1u,
	       "stalled HW VBL falls back to timer callback at full refresh cadence and probes ACK recovery");
	const unsigned syncBeforeToggle = hwFb.hwSyncCalls;
	expect(hwFb.setInterruptState(hwState.interrupt, 0) == kIOReturnSuccess &&
	       hwFb.fVblHwArmed && hwFb.hwSyncCalls == syncBeforeToggle,
	       "disabling VBL cancels timer without churning hardware VBL arm state");
	// Re-enabling while HW VBL is still stalled must arm periodUs, NOT 100 ms.
	expect(hwFb.setInterruptState(hwState.interrupt, kEnabledInterruptState) == kIOReturnSuccess &&
	       hwFb.hwSyncCalls == syncBeforeToggle && hwFb.timer.period == 16667u,
	       "re-enabling VBL while HW VBL is stalled keeps full refresh cadence (no 100ms stall)");
	// A hardware VBL arriving while fVblEnabled == false must still refresh fVblLastHwNs without firing callback.
	expect(hwFb.setInterruptState(hwState.interrupt, 0) == kIOReturnSuccess,
	       "disable VBL before background HW VBL tick");
	const unsigned callsBeforeBgHw = hwState.calls;
	hwFb.onHardwareVbl(0u);
	expect(hwState.calls == callsBeforeBgHw && hwFb.fVblLastHwNs == hwFb.fakeNowNs,
	       "background HW VBL refreshes freshness timestamp without invoking disabled callback");
	hwFb.fakeNowNs += 5000000ULL; // 5 ms < 2 * 16.667 ms
	expect(hwFb.setInterruptState(hwState.interrupt, kEnabledInterruptState) == kIOReturnSuccess &&
	       hwFb.timer.period == rdna4vbl::kWatchdogMinUs,
	       "re-enabling VBL after fresh background HW VBL uses low-rate watchdog cadence");
	expect(hwFb.unregisterInterrupt(hwState.interrupt) == kIOReturnSuccess &&
	       !hwFb.fVblHwArmed && hwFb.drainCalls == 1u,
	       "unregisterInterrupt disarms hardware VBL and invokes synchronous dispatch drain barrier");
	expect(target.retainCount == 1 && !hwFb.dispatchHeld && !framebuffer.dispatchHeld,
	       "target retain/release and dispatch lock stay balanced across normal and re-entrant paths");

	// Ordering & compile-time lock-order audit on real extracted onDriverReady() and setDisplayMode().
	{
		auto traceIndex = [](const char *needle) -> int {
			for (size_t i = 0; i < gTrace.size(); ++i) {
				if (gTrace[i] == needle) return static_cast<int>(i);
			}
			return -1;
		};
		GarnetDriver ordDriver;
		fakeDriver = &ordDriver;
		AMDGarnetPrimaryFramebuffer ordFb;
		ordFb.hwVblAvailable = true;
		ordFb.fVblEnabled = true;
		ordFb.fCursorHwAvailable = true;
		ordFb.fPeerRegistered = false;
		ordFb.fModeTable.consoleWidth = 1920u;
		ordFb.fModeTable.consoleHeight = 1080u;
		ordFb.fModeTable.consoleRowBytes = 1920u * 4u;
		ordFb.fModeTable.activeModeId = 1u;
		ordFb.fModeTable.list.count = 2u;
		ordFb.fModeTable.list.modes[0].modeId = 1u;
		ordFb.fModeTable.list.modes[0].timing =
		    rdna4edidmodes::makeCvtRb2Timing(1920u, 1080u, 60u, 60000u, 148500000ULL);
		ordFb.fModeTable.list.modes[1].modeId = 2u;
		ordFb.fModeTable.list.modes[1].timing =
		    rdna4edidmodes::makeCvtRb2Timing(1920u, 1080u, 240u, 240000u, 594000000ULL);
		ordFb.fCurrentMode = 1;
		ordFb.fCurrentDepth = 0;

		gLockOrderViolations = 0u;
		gTrace.clear();
		gRecordTrace = true;
		ordFb.onDriverReady(&ordDriver);
		gRecordTrace = false;

		const int idxPeer = traceIndex("registerPeer");
		const int idxOpt  = traceIndex("optimizeDet0");
		const int idxVbl  = traceIndex("vblArm");
		const int idxHpd  = traceIndex("hpdArm");
		expect(idxPeer >= 0 && idxOpt > idxPeer && idxVbl > idxOpt && idxHpd > idxVbl,
		       "onDriverReady registers peer and optimizes DET0/UCLK strictly before arming VBL/HPD");
		expect(gLockOrderViolations == 0u,
		       "onDriverReady never acquires fDpmsLock or fCursorLock under a display lease");

		// setDisplayMode ordering: drain -> fams2Disarm -> txnBeginX -> scanEscape -> applyMode -> txnEndX -> optimizeDet0 -> cursorReprogram -> vblArm -> optcProbe -> dispModeChange
		ordFb.fFams2State.fams2Armed = true;
		gMockScanActive = true;
		gMockTxnAllowed = true;
		ordFb.mockApplyResult = true;
		gTrace.clear();
		gRecordTrace = true;
		const IOReturn rcOk = ordFb.setDisplayMode(2, 0);
		gRecordTrace = false;
		expect(rcOk == kIOReturnSuccess && ordFb.fCurrentMode == 2 && ordFb.lastApplyDeferredPolicy,
		       "setDisplayMode succeeds, updates mode, and defers post-mode policy until after X release");
		const int iDisarm = traceIndex("vblDisarm");
		const int iDrain  = traceIndex("vblDrain");
		const int iFams2  = traceIndex("fams2Disarm");
		const int iBegX   = traceIndex("txnBeginX");
		const int iEsc    = traceIndex("scanEscape");
		const int iApply  = traceIndex("applyMode");
		const int iEndX   = traceIndex("txnEndX");
		const int iPol    = traceIndex("optimizeDet0");
		const int iCur    = traceIndex("cursorReprogram");
		const int iVblOn  = traceIndex("vblArm");
		const int iDisp   = traceIndex("dispModeChange");
		expect(iDisarm >= 0 && iDrain > iDisarm && iFams2 > iDrain && iBegX > iFams2 &&
		       iEsc > iBegX && iApply > iEsc && iEndX > iApply && iPol > iEndX &&
		       iCur > iPol && iVblOn > iCur && iDisp > iVblOn,
		       "setDisplayMode enforces drain -> FAMS2 disarm -> X -> scanEscape -> apply -> X release -> policy -> cursor -> vblArm -> mode-change");
		expect(gLockOrderViolations == 0u && !gDisplayLeaseHeld,
		       "setDisplayMode obeys lock order (never acquires fDpmsLock/fCursorLock under display lease) and releases lease");

		// Lease contention returns kIOReturnBusy and re-arms VBL without changing mode.
		gMockTxnAllowed = false;
		gTrace.clear();
		gRecordTrace = true;
		const IOReturn rcBusy = ordFb.setDisplayMode(1, 0);
		gRecordTrace = false;
		expect(rcBusy == kIOReturnBusy && ordFb.fCurrentMode == 2 && traceIndex("vblArm") >= 0 &&
		       traceIndex("applyMode") < 0,
		       "setDisplayMode returns kIOReturnBusy on lease contention and re-arms VBL");

		// Depth 1 (30-bit ARGB2101010) rejected while gate is OFF, accepted for depth-only switch when gated ON + 10 bpc sink/link.
		gMockTxnAllowed = true;
		gMockScanActive = true;
		expect(ordFb.setDisplayMode(2, 1) == kIOReturnUnsupported && ordFb.fCurrentDepth == 0,
		       "setDisplayMode rejects depth 1 while fb30 gate is off");
		// Synthesize valid 10 bpc EDID header + checksum.
		ordFb.fEdid[0] = 0x00u;
		for (size_t i = 1u; i <= 6u; ++i) ordFb.fEdid[i] = 0xffu;
		ordFb.fEdid[7] = 0x00u;
		ordFb.fEdid[20] = 0x80u | (3u << 4); // digital 10 bpc
		uint32_t csum = 0u;
		for (size_t i = 0u; i < 127u; ++i) csum += ordFb.fEdid[i];
		ordFb.fEdid[127] = static_cast<uint8_t>(0u - csum);
		ordFb.fFb30Gate = true;
		ordFb.fActiveLinkBpc = 10u;
		ordFb.clearConsoleCalls = 0u;
		gTrace.clear();
		gRecordTrace = true;
		const IOReturn rcDepth = ordFb.setDisplayMode(2, 1);
		gRecordTrace = false;
		expect(rcDepth == kIOReturnSuccess && ordFb.fCurrentMode == 2 && ordFb.fCurrentDepth == 1 &&
		       ordFb.lastPlaneDepth == 1 && ordFb.clearConsoleCalls == 1u,
		       "depth-only 0 -> 1 switch succeeds, updates fCurrentDepth, and clears console VRAM");
		const int iEscD   = traceIndex("scanEscape");
		const int iPlaneD = traceIndex("applyPlaneDepth");
		const int iEndXD  = traceIndex("txnEndX");
		const int iClrD   = traceIndex("clearConsole");
		expect(iEscD >= 0 && iPlaneD > iEscD && iEndXD > iPlaneD && iClrD > iEndXD &&
		       traceIndex("applyMode") < 0 && gLockOrderViolations == 0u,
		       "depth-only switch escapes scanout under exclusive txn, skips link retrain, and clears VRAM outside txn");

		gMockScanActive = false;
		fakeDriver = nullptr;
	}

	std::printf("primary_vbl_test: %d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
