//
//  GarnetNativeClient.cpp - see the header. The contract is driver design (ABI 1.1 addendum: selectors 9..14, 0.0.603; ABI 1.9: selector 21, the class rename and the uid-88 policy, 0.0.612).
//
#include "GarnetNativeClient.hpp"
#include "GarnetDriver.hpp"
#include "amd/amdgpu_init.h"
#include "amd/native_s1c.h"
#include "amd/native_open_policy_pure.h"   // 0.0.612: the open decision (uid 88 behind garnet-metal-ws=1)
#include "amd/amdgpu_log.h"
#include "dcn/dcn.hpp"
#include "GarnetAccelLink.hpp"   // garnet_accel_link::accelerator()
#include "amd/native_disp.h"     // 0.0.617 (K1): rdna4disp_on_ws_client_closed

#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>   // PE_parse_boot_argn (garnet-metal-ws)
#include <sys/kauth.h>        // kauth_cred_get / kauth_cred_getuid: the opening thread's credential
#include <kern/task.h>         // current_task (selector 21: only a thread of the owning task may import)
#include <sys/proc.h>          // 0.0.640 (G4): proc_name / proc_selfpid - the opener's executable name for the APP allow-list
#include "amd/garnet_app_policy_pure.h"   // 0.0.641: kLogPerSec, ws_already_open (g2) via g4
#include "GarnetAppKey.h"      // 0.0.640 (G4): rdna4a_comm_key (shared with tools/rdna4/native/garnettest.c)

#define NCLOG(fmt, ...) AMDGPU_LOG("native-s1c", fmt, ##__VA_ARGS__)

OSDefineMetaClassAndStructors(IOAccelGarnetNativeClient, IOUserClient)

IOReturn IOAccelGarnetNativeClient::create(GarnetDriver *owner, IOService *attachTo, rdna4native::policy::Route route, task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                    IOUserClient **handler) {
	if (!owner || !attachTo || !handler) return kIOReturnBadArgument;
	if (!rdna4native::policy::route_valid((uint32_t)route)) return kIOReturnBadArgument;
	// 0.0.656 (G6): the GarnetDriver route attaches to the owner itself; the accelerator route attaches to the accelerator the aux kext handed in (start() proves it is the registered one) - never to the owner.
	if (route == rdna4native::policy::kRouteBringup && static_cast<IOService *>(owner) != attachTo) return kIOReturnBadArgument;
	if (route == rdna4native::policy::kRouteAccelerator && static_cast<IOService *>(owner) == attachTo) return kIOReturnBadArgument;
	auto *uc = OSTypeAlloc(IOAccelGarnetNativeClient);
	if (!uc) return kIOReturnNoMemory;
	if (!uc->initWithTask(owningTask, securityID, type, properties)) {
		uc->release();
		return kIOReturnNotPrivileged;   // non-root (the contract maps it to -EACCES)
	}
	uc->owner = owner;
	uc->route = route;
	// The gate, exclusivity and the fresh tree. Nothing has been attached yet, so a refusal is a plain release.
	// 0.0.627 (G2): the open returns this client's session (slot, id); the WindowServer note is set by the open itself (`hangtest` refuses by name while one is open).
	amdgpu::N1cRef ref { 0u, 0u };
	const IOReturn rc = amdgpu::n1c_open(*owner->bringupContext(), uc->wsSession, &ref);
	if (rc != kIOReturnSuccess) { uc->release(); return rc; }
	uc->sessSlot = ref.slot; uc->sessId = ref.id;
	// 0.0.640 (G4): an APP session is marked before the client is returned (no selector can have run yet); if the mark is refused the session is closed again.
	if (uc->appSession) {
		const IOReturn mrc = amdgpu::n1c_mark_app(ref, uc->appKey);
		if (mrc != kIOReturnSuccess) { amdgpu::n1c_close(ref, "app mark refused"); uc->release(); return mrc; }
	}
	__atomic_store_n(&uc->opened, true, __ATOMIC_RELEASE);
	if (!uc->attach(attachTo)) { __atomic_store_n(&uc->opened, false, __ATOMIC_RELEASE); amdgpu::n1c_close(ref, "attach failed"); uc->release(); return kIOReturnInternalError; }
	if (!uc->start(attachTo))  { __atomic_store_n(&uc->opened, false, __ATOMIC_RELEASE); uc->detach(attachTo); amdgpu::n1c_close(ref, "start failed"); uc->release(); return kIOReturnInternalError; }
	const int pid = proc_selfpid();
	char comm[32] {};
	proc_name(pid, comm, (int)sizeof(comm));
	NCLOG("session owner: slot %u session %u pid %d process \"%s\" route %u", ref.slot, ref.id, pid, comm, (uint32_t)route);
	*handler = uc;
	return kIOReturnSuccess;
}

IOReturn IOAccelGarnetNativeClient::createDelegated(GarnetDriver *owner, IOService *accel, task_t owningTask, void *securityID, UInt32 type,
                                                    IOUserClient *outerClient, IOAccelGarnetNativeClient **out) {
	if (!owner || !accel || !outerClient || !out) return kIOReturnBadArgument;
	if (static_cast<IOService *>(owner) == accel) return kIOReturnBadArgument;
	auto *uc = OSTypeAlloc(IOAccelGarnetNativeClient);
	if (!uc) return kIOReturnNoMemory;
	if (!uc->initWithTask(owningTask, securityID, type, nullptr)) {
		uc->release();
		return kIOReturnNotPrivileged;
	}
	uc->owner = owner;
	uc->route = rdna4native::policy::kRouteAccelerator;
	uc->delegateClient = outerClient;
	amdgpu::N1cRef ref { 0u, 0u };
	const IOReturn rc = amdgpu::n1c_open(*owner->bringupContext(), uc->wsSession, &ref);
	if (rc != kIOReturnSuccess) { uc->release(); return rc; }
	uc->sessSlot = ref.slot; uc->sessId = ref.id;
	if (uc->appSession) {
		const IOReturn mrc = amdgpu::n1c_mark_app(ref, uc->appKey);
		if (mrc != kIOReturnSuccess) { amdgpu::n1c_close(ref, "app mark refused"); uc->release(); return mrc; }
	}
	__atomic_store_n(&uc->opened, true, __ATOMIC_RELEASE);
	const int pid = proc_selfpid();
	char comm[32] {};
	proc_name(pid, comm, (int)sizeof(comm));
	NCLOG("session owner: slot %u session %u pid %d process \"%s\" route %u (submitter)",
	      ref.slot, ref.id, pid, comm, (uint32_t)rdna4native::policy::kRouteAccelerator);
	*out = uc;
	return kIOReturnSuccess;
}

void IOAccelGarnetNativeClient::closeDelegated(const char *how) {
	if (__atomic_exchange_n(&opened, false, __ATOMIC_ACQ_REL)) {
		uint64_t lastSub = 0ull, accumNs = 0ull;
		if (amdgpu::n1c_session_gpu_time(amdgpu::N1cRef{ sessSlot, sessId }, &lastSub, &accumNs)) {
			__atomic_store_n(&cachedLastSubAbs, lastSub, __ATOMIC_RELEASE);
			__atomic_store_n(&cachedAccumGpuNs, accumNs, __ATOMIC_RELEASE);
		}
		rdna4disp_on_ws_client_closed(wsSession);
		IOUserClient *mapOwner = delegateClient ? delegateClient : static_cast<IOUserClient *>(this);
		amdgpu::n1c_unmap_for_close(amdgpu::N1cRef{ sessSlot, sessId }, mapOwner);
		amdgpu::n1c_close(amdgpu::N1cRef{ sessSlot, sessId }, how ? how : "submitter-close");
	}
}

void IOAccelGarnetNativeClient::readGpuTime(uint64_t *lastSubmittedAbsTime, uint64_t *accumulatedGpuTimeNs) const {
	if (!lastSubmittedAbsTime || !accumulatedGpuTimeNs) return;
	if (__atomic_load_n(&opened, __ATOMIC_ACQUIRE)) {
		uint64_t lastSub = 0ull, accumNs = 0ull;
		if (amdgpu::n1c_session_gpu_time(amdgpu::N1cRef{ sessSlot, sessId }, &lastSub, &accumNs)) {
			*lastSubmittedAbsTime = lastSub;
			*accumulatedGpuTimeNs = accumNs;
			return;
		}
	}
	*lastSubmittedAbsTime = __atomic_load_n(&cachedLastSubAbs, __ATOMIC_ACQUIRE);
	*accumulatedGpuTimeNs = __atomic_load_n(&cachedAccumGpuNs, __ATOMIC_ACQUIRE);
}

// Boot-arg garnet-metal-ws, latched once (0 unset, 1 off, 2 on; rdna4native::policy::kLatch*). Default ON; garnet-metal-ws=0 disables uid-88 admission.
static volatile UInt32 gMetalWsLatch = rdna4native::policy::kLatchUnset;
void IOAccelGarnetNativeClient::latchBootArgs() {
	uint32_t v = 0;
	const bool present = PE_parse_boot_argn("garnet-metal-ws", &v, sizeof(v));
	(void)OSCompareAndSwap(rdna4native::policy::kLatchUnset, rdna4native::policy::latch_value(present, v), &gMetalWsLatch);   // the first writer wins; never re-read
}

bool IOAccelGarnetNativeClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) {
	if (!super::initWithTask(owningTask, securityID, type, properties)) return false;
	// 0.0.612: root (administrator) as always; ALSO uid 88 (_windowserver) only when boot-arg garnet-metal-ws=1 was latched and no client is open. The decision is
	// rdna4native::policy::open_decision (pure, host-tested): with the boot-arg absent it is "admit iff administrator", the 0.0.611 policy. IOServiceOpen runs on the caller's
	// thread, so kauth_cred_get() is the opener's credential (its effective uid).
	privileged = false;
	if (gMetalWsLatch == rdna4native::policy::kLatchUnset) latchBootArgs();
	const bool admin = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
	const uint32_t uid = (uint32_t)kauth_cred_getuid(kauth_cred_get());
	// 0.0.640 (G4): the third role. Only an ordinary user (uid >= 501, not root) with BOTH boot-args set is ever looked up: proc_name(proc_selfpid()) (the opener's executable name,
	// GarnetAppKey.h) against the kernel allow-list. With the boot-args off nothing here runs and app_refine hands back open_decision's verdict unchanged.
	const bool appsOn = amdgpu::n1c_apps_enabled();
	bool onAllow = false, struckOut = false, deniedOut = false, strictOut = false;
	if (appsOn && !admin && uid >= rdna4native::policy::kAppMinUid) {
		char comm[RDNA4A_COMM_MAX + 1] = { 0 };
		proc_name(proc_selfpid(), comm, (int)sizeof comm);   // the p_comm of the opening process (IOServiceOpen runs on its thread); the same pair GarnetDriver.cpp already uses
		comm[RDNA4A_COMM_MAX] = 0;
		onAllow = amdgpu::n1c_app_allowed(comm, &struckOut, &deniedOut, &strictOut);
		videoHelper = rdna4native::policy::video_helper_name(comm);
		appKey = rdna4a_comm_key(comm);
		static volatile UInt32 gAppOpenLogged = 0;   // the first 64 lines: every Metal-enumerating process probes the bundle's gate once, so a refusal must not flood the log
		if (gAppOpenLogged < 64u && OSIncrementAtomic((volatile SInt32 *)&gAppOpenLogged) < 64)
			NCLOG("app open: uid %u process \"%s\" key %#llx: %s", uid, comm, (unsigned long long)rdna4a_comm_key(comm),
			      onAllow ? (strictOut ? "admitted (strict allow-list)" : "admitted")
			      : deniedOut ? "REFUSED: on the denylist"
			      : struckOut ? "REFUSED: struck out (3 automatic recoveries blamed on this name this boot)"
			      : "REFUSED: not on the strict allow-list");
	}
	const rdna4native::policy::OpenDecision d = rdna4native::policy::app_refine(
	    rdna4native::policy::open_decision(admin, uid, rdna4native::policy::latch_is_on(gMetalWsLatch),
	                                          rdna4native::g2::ws_already_open(appsOn, amdgpu::n1c_is_open(), amdgpu::n1c_ws_is_open())), uid, appsOn, onAllow);   // 0.0.641: apps ON = only a WindowServer session blocks a WindowServer open
	if (!d.admit) {
		if (d.reason != rdna4native::policy::kReasonAppNotAllowed) {   // 0.0.640: a not-allow-listed app is logged by the rate-limited "app open" line above
			uint32_t suppressed = 0;   // 0.0.641: at most rdna4native::g4::kLogPerSec of these lines per second (every Metal process of a user session probes the open)
			if (amdgpu::n1c_log_gate(&suppressed)) {
				if (suppressed != 0u) NCLOG("open refused: %u earlier line(s) of this kind were suppressed by the rate limit (%u per second)", suppressed, rdna4native::g4::kLogPerSec);
				NCLOG("open refused: uid %u, reason: %s", uid, rdna4native::policy::open_reason_text(d.reason));
			}
		}
		return false;
	}
	NCLOG("open admitted: uid %u, reason: %s", uid, rdna4native::policy::open_reason_text(d.reason));
	privileged = true;
	adminClient = d.reason == rdna4native::policy::kReasonAdmin;   // 0.0.612: the uid-88 path is NOT an administrator (selector_allowed limits it)
	wsSession = d.reason == rdna4native::policy::kReasonWindowServer;   // 0.0.627 (G2): THIS client's session is WindowServer's (the close-disarm rule keys on it)
	appSession = d.reason == rdna4native::policy::kReasonApp;           // 0.0.640 (G4): THIS client is an allow-listed user application (never ReadRegs / scanout; the 25 % VRAM budget)
	task = owningTask;
	return true;
}

bool IOAccelGarnetNativeClient::start(IOService *provider) {
	// 0.0.656 (G6): the provider must be what the route says. Driver route: the owner (a GarnetDriver, as before 0.0.656). Accelerator route: the accelerator the aux kext registered with device_open (identity only). Nothing else.
	const bool isOwner = provider != nullptr && provider == static_cast<IOService *>(owner) && OSDynamicCast(GarnetDriver, provider) != nullptr;
	const bool isAccel = provider != nullptr && provider == garnet_accel_link::accelerator();
	if (!rdna4native::policy::start_provider_ok(route, isOwner, isAccel)) return false;
	return super::start(provider);
}

// Cleanup is idempotent (n1c_close), and runs from every path the contract names: clientClose, clientDied (which calls clientClose) and stop.
void IOAccelGarnetNativeClient::stop(IOService *provider) {
	if (__atomic_exchange_n(&opened, false, __ATOMIC_ACQ_REL)) { rdna4disp_on_ws_client_closed(wsSession); amdgpu::n1c_unmap_for_close(amdgpu::N1cRef{ sessSlot, sessId }, this); amdgpu::n1c_close(amdgpu::N1cRef{ sessSlot, sessId }, "stop"); }
	super::stop(provider);
}

IOReturn IOAccelGarnetNativeClient::clientClose() {
	if (__atomic_exchange_n(&opened, false, __ATOMIC_ACQ_REL)) { rdna4disp_on_ws_client_closed(wsSession); amdgpu::n1c_unmap_for_close(amdgpu::N1cRef{ sessSlot, sessId }, this); amdgpu::n1c_close(amdgpu::N1cRef{ sessSlot, sessId }, "clientClose"); terminate(); }
	return kIOReturnSuccess;
}

IOReturn IOAccelGarnetNativeClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
	if (!memory) return kIOReturnBadArgument;
	*memory = nullptr;
	if (!__atomic_load_n(&opened, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
	return amdgpu::n1c_memory_for_handle(amdgpu::N1cRef{ sessSlot, sessId }, (uint32_t)type, options, memory);
}

// Every selector's shape is checked here, exactly: scalar counts, struct input/output sizes, and that nothing arrives out of line.
IOReturn IOAccelGarnetNativeClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                                            OSObject *target, void *reference) {
	(void)dispatch; (void)target; (void)reference;
	if (!args || !__atomic_load_n(&opened, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
	if (args->structureInputDescriptor != nullptr || args->structureOutputDescriptor != nullptr) return kIOReturnBadArgument;
	const uint32_t sic = args->scalarInputCount, soc = args->scalarOutputCount, sis = args->structureInputSize, sos = args->structureOutputSize;
	const uint64_t *si = args->scalarInput;
	uint64_t *so = args->scalarOutput;
	const amdgpu::N1cRef r { sessSlot, sessId };   // 0.0.627 (G2): this client's session, carried by every engine call
	auto shape = [&](uint32_t wantSic, uint32_t wantSoc, uint32_t wantSis, uint32_t wantSos) {
		return sic == wantSic && soc == wantSoc && sis == wantSis && sos == wantSos &&
		       (wantSis == 0 || args->structureInput != nullptr) && (wantSos == 0 || args->structureOutput != nullptr);
	};
	// 0.0.656 (G6): a client attached to the accelerator reaches the APP selector set (0, 1, 3..8, 21) ONLY, whatever its role: 19 / 20 (the Metal nub publish / withdraw) would terminate its own provider, ReadRegs and the
	// scanout set belong to the GarnetDriver route. (The checks below still apply on top: this one only narrows.)
	if (!rdna4native::policy::route_selector_ok(route, selector)) {
		if (appSession) amdgpu::n1c_app_sel_note(selector, false);
		static volatile UInt32 gRouteSelRefusedLogged = 0;
		if (gRouteSelRefusedLogged < 16u && OSIncrementAtomic((volatile SInt32 *)&gRouteSelRefusedLogged) < 16) NCLOG("selector %u refused: not permitted on the accelerator route (APP selector set only)", selector);
		return kIOReturnNotPrivileged;
	}
	// 0.0.612 (review item E): a client admitted by the uid-88 rule reaches only selectors 0..14 and 21. An administrator client reaches every selector, as before.
	if (!rdna4native::policy::selector_allowed(adminClient, selector)) {
		if (appSession) amdgpu::n1c_app_sel_note(selector, false);
		static volatile UInt32 gSelRefusedLogged = 0;
		if (gSelRefusedLogged < 16u && OSIncrementAtomic((volatile SInt32 *)&gSelRefusedLogged) < 16) NCLOG("selector %u refused: not permitted for a uid-88 (non-administrator) client", selector);
		return kIOReturnNotPrivileged;
	}
	if (appSession && !rdna4native::policy::selector_allowed_for_app(selector, videoHelper)) {
		amdgpu::n1c_app_sel_note(selector, false);
		static volatile UInt32 gAppSelRefusedLogged = 0;
		if (gAppSelRefusedLogged < 16u && OSIncrementAtomic((volatile SInt32 *)&gAppSelRefusedLogged) < 16) NCLOG("selector %u refused: not permitted for an APP (user application) client", selector);
		return kIOReturnNotPrivileged;
	}
	if (appSession) amdgpu::n1c_app_sel_note(selector, true);
	switch (selector) {
	case RDNA4N_SEL_HELLO:
		if (!shape(2, 4, 0, 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_hello(r, si[0], si[1], so);
	case RDNA4N_SEL_QUERYINFO:
		if (!shape(0, 0, 0, sizeof(rdna4n_info)) &&
		    !(so && shape(0, RDNA4N_CHIP_INFO_WORDS, 0, sizeof(rdna4n_info)))) return kIOReturnBadArgument;
		return amdgpu::n1c_query_info(r, static_cast<rdna4n_info *>(args->structureOutput), soc ? so : nullptr);
	case RDNA4N_SEL_QUERY_VIDEO:
		if (!shape(0, 0, 0, sizeof(rdna4n_video_info))) return kIOReturnBadArgument;
		return amdgpu::n1c_query_video(r, static_cast<rdna4n_video_info *>(args->structureOutput));
	case RDNA4N_SEL_QUERY_TIMESTAMP:
		if (!shape(0, 1, 0, 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_query_timestamp(r, so);
	case RDNA4N_SEL_READREGS: {
		if (sic != 3 || soc != 0 || sis != 0) return kIOReturnBadArgument;
		if (si[1] < 1 || si[1] > 16 || sos != (uint32_t)si[1] * 4u || args->structureOutput == nullptr) return kIOReturnBadArgument;
		return amdgpu::n1c_read_regs(r, si[0], si[1], si[2], static_cast<uint32_t *>(args->structureOutput));
	}
	case RDNA4N_SEL_BOCREATE_APP:
	case RDNA4N_SEL_BOCREATE:
		if (!shape(0, 4, sizeof(rdna4n_gem_create_in), 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_bo_create(r, static_cast<const rdna4n_gem_create_in *>(args->structureInput), so);
	case RDNA4N_SEL_BOFREE:
		if (!shape(1, 0, 0, 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_bo_free(r, si[0]);
	case RDNA4N_SEL_GEMVA:
		if (!shape(0, 0, sizeof(rdna4n_gem_va), 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_gem_va(r, static_cast<const rdna4n_gem_va *>(args->structureInput));
	case RDNA4N_SEL_CTX:
		if (!shape(0, 0, sizeof(rdna4n_ctx), sizeof(rdna4n_ctx))) return kIOReturnBadArgument;
		return amdgpu::n1c_ctx(r, static_cast<const rdna4n_ctx *>(args->structureInput), static_cast<rdna4n_ctx *>(args->structureOutput));
	case RDNA4N_SEL_SUBMIT: {
		// 32 + 32*n bytes: the size is checked against num_ibs inside the parser; here only the shape and the ceiling.
		if (sic != 0 || soc != 1 || sos != 0 || sis < 32u + 32u || sis > 32u + 32u * RDNA4N_MAX_IBS || args->structureInput == nullptr)
			return kIOReturnBadArgument;
		return amdgpu::n1c_submit(r, static_cast<const uint8_t *>(args->structureInput), sis, so);
	}
	case RDNA4N_SEL_BUFFER_COPY_APP:
	case RDNA4N_SEL_BUFFER_COPY:
	case RDNA4N_SEL_BUFFER_FILL:
		if (!shape(0, 1, sizeof(rdna4n_buffer_op), 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_buffer_op(r, static_cast<const rdna4n_buffer_op *>(args->structureInput), selector == RDNA4N_SEL_BUFFER_FILL, so);
	case RDNA4N_SEL_WAITSEQ:
		if (!shape(3, 3, 0, 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_wait(r, si[0], si[1], so);
	// ---- ABI 1.1 (0.0.603): the scanout selectors. bind() arms the display layer (idempotent; it writes no register) - on a native boot no
	// accel verb ever does, so the first scanout call is what binds it.
	case RDNA4N_SEL_SCAN_QUERY:
		if (!shape(0, 0, 0, sizeof(rdna4n_scan_query))) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_scan_query(r, static_cast<rdna4n_scan_query *>(args->structureOutput));
	case RDNA4N_SEL_SCAN_ACQUIRE:
		if (!shape(1, 2, 0, 0)) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_scan_acquire(r, si[0], so);
	case RDNA4N_SEL_SCAN_REGISTER:
		if (!shape(0, 2, sizeof(rdna4n_scan_reg), 0)) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_scan_register(r, static_cast<const rdna4n_scan_reg *>(args->structureInput), so);
	case RDNA4N_SEL_SCAN_PRESENT:
		if (!shape(2, 3, 0, 0)) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_scan_present(r, si[0], si[1], so);
	case RDNA4N_SEL_SCAN_STATUS:
		if (!shape(0, 0, 0, sizeof(rdna4n_scan_status))) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_scan_status(r, static_cast<rdna4n_scan_status *>(args->structureOutput));
	case RDNA4N_SEL_SCAN_RELEASE:
		if (!shape(0, 2, 0, 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_scan_release(r, so);
	// ---- ABI 1.11 (0.0.661, M6 Stage 1b): instance 2 (the monitor B). Same shape rules; the latches, the instance and every refusal are n1c_scanx_*'s own (before any register read).
	case RDNA4N_SEL_SCANX_ACQUIRE: {
		if (!(soc == 4u || soc == 5u) || !shape(2, soc, 0, 0)) return kIOReturnBadArgument;      // ABI 1.12: four output words (1.11) or five (the fifth is the instance's geometry)
		if (rdna4m6_latched_on() && rdna4m6flip_latched_on()) (void)rdna4dcn::bind(owner);   // N1: the display layer is bound only AFTER the latch check, so 'latch off -> nothing touched' is literal
		uint64_t o5[5] = { 0, 0, 0, 0, 0 };
		const IOReturn arc = amdgpu::n1c_scanx_acquire(r, si[0], si[1], o5);
		if (arc == kIOReturnSuccess) for (uint32_t i = 0; i < soc; i++) so[i] = o5[i];      // exactly as many words as the caller's buffer holds
		return arc;
	}
	case RDNA4N_SEL_SCANX_REGISTER:
		if (!shape(1, 2, sizeof(rdna4n_scan_reg), 0)) return kIOReturnBadArgument;
		if (rdna4m6_latched_on() && rdna4m6flip_latched_on()) (void)rdna4dcn::bind(owner);   // N1: the display layer is bound only AFTER the latch check, so 'latch off -> nothing touched' is literal
		return amdgpu::n1c_scanx_register(r, si[0], static_cast<const rdna4n_scan_reg *>(args->structureInput), so);
	case RDNA4N_SEL_SCANX_PRESENT:
		if (!shape(3, 3, 0, 0)) return kIOReturnBadArgument;
		if (rdna4m6_latched_on() && rdna4m6flip_latched_on()) (void)rdna4dcn::bind(owner);   // N1: the display layer is bound only AFTER the latch check, so 'latch off -> nothing touched' is literal
		return amdgpu::n1c_scanx_present(r, si[0], si[1], si[2], so);
	case RDNA4N_SEL_SCANX_STATUS:
		if (!shape(1, 4, 0, sizeof(rdna4n_scan_status))) return kIOReturnBadArgument;
		if (rdna4m6_latched_on() && rdna4m6flip_latched_on()) (void)rdna4dcn::bind(owner);   // N1: the display layer is bound only AFTER the latch check, so 'latch off -> nothing touched' is literal
		return amdgpu::n1c_scanx_status(r, si[0], static_cast<rdna4n_scan_status *>(args->structureOutput), so);
	case RDNA4N_SEL_SCANX_RELEASE:
		if (!shape(1, 2, 0, 0)) return kIOReturnBadArgument;
		return amdgpu::n1c_scanx_release(r, si[0], so);
	// ---- ABI 1.2 (0.0.604): the DISPCLK/DPPCLK experiment. bind() arms the display layer (idempotent; no register written): the step reads the OTG frame
	// counter through the scanout status code.
	case RDNA4N_SEL_DAL_STEP:
		if (!shape(2, 0, 0, sizeof(rdna4n_dal_result))) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_dal_step(r, si[0], si[1], static_cast<rdna4n_dal_result *>(args->structureOutput));
	// ---- ABI 1.3 (0.0.605): the timed mode trial. bind() arms the display layer (idempotent; on a native boot it also takes the golden register copy, read-only).
	case RDNA4N_SEL_MODE_TRIAL:
		if (!shape(3, 0, 0, sizeof(rdna4n_mode_result))) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_mode_trial(r, si[0], si[1], si[2], static_cast<rdna4n_mode_result *>(args->structureOutput));
	// ---- ABI 1.7 (0.0.609): the HELD mode of row 120. bind() as for the trial.
	case RDNA4N_SEL_MODE_HOLD:
		if (!shape(2, 0, 0, sizeof(rdna4n_mode_result))) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_mode_hold(r, si[0], si[1], static_cast<rdna4n_mode_result *>(args->structureOutput));
	case RDNA4N_SEL_MODE_RELEASE:
		if (!shape(1, 0, 0, sizeof(rdna4n_mode_result))) return kIOReturnBadArgument;
		(void)rdna4dcn::bind(owner);
		return amdgpu::n1c_mode_release(r, si[0], static_cast<rdna4n_mode_result *>(args->structureOutput));
	// ---- ABI 1.8: selector numbers stay reserved; GarnetAccelerator matches IOPCIDevice directly.
	case RDNA4N_SEL_METAL_NUB_PUBLISH:
	case RDNA4N_SEL_METAL_NUB_WITHDRAW:
		return kIOReturnUnsupported;
	// ---- ABI 1.9 (0.0.612): host-memory import (milestone #11 step 11c). The task is the one this client was opened with (the caller's own address space).
	case RDNA4N_SEL_BO_IMPORT_HOST_APP:
	case RDNA4N_SEL_BO_IMPORT_HOST:
		if (!shape(4, 4, 0, 0)) return kIOReturnBadArgument;
		// 0.0.612 (review item B): only a thread of the task this client was opened with may import: the range is read from THAT task's address space.
		if (!rdna4native::policy::import_caller_ok(current_task(), task)) {
			static volatile UInt32 gImportCallerLogged = 0;
			if (OSCompareAndSwap(0, 1, &gImportCallerLogged)) NCLOG("import refused: the caller is not the task that opened this client (logged once)");
			return kIOReturnNotPermitted;
		}
		return amdgpu::n1c_bo_import_host(r, task, si[0], si[1], si[2], si[3], so);
	default:
		break;
	}
	return kIOReturnBadArgument;   // an unknown selector on the native client: nothing falls through to IOUserClient's dispatch
}
