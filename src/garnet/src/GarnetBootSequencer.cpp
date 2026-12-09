//
//  GarnetBootSequencer.cpp - pure-IOKit boot sequencing for GarnetAccelerator.
//  Holds adjustBusy(+1) on GarnetDriver from before registerService() until the
//  accelerator is born armed (or fails/skips/times out at 15 s), so WindowServer's
//  IOKitWaitQuiet observes the finished accelerator on its first start.
//
#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#include "GarnetBootSequencer.hpp"
#include "GarnetAccelLink.hpp"
#include "GarnetDisplayNub.hpp"
#include "GarnetDriver.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "syskc_latebind.hpp"
#include "amd/garnet_boot_default_pure.h"
#include "amd/native_agdc_pure.h"
#include "amd/native_disp.h"
#include "amd/native_display_identity.h"
#include "amd/native_s1b.h"
#include "amd/native_s1c.h"
#include "amd/amdgpu_log.h"
#include "dcn/agdc_service.hpp"
#include "dcn/dcn.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>

#define BTLOG(fmt, ...) AMDGPU_LOG("bootseq", fmt, ##__VA_ARGS__)

namespace {

static const char kAccelBundleId[] = "org.garnet.accel";
constexpr uint32_t kPollSliceMs    = 25u;
constexpr uint32_t kCancelWaitMs   = 1000u;
constexpr uint32_t kActiveHoldCapMs = garnetboot::hold_cap_ms(GARNET_BOOTKC_LATEBIND != 0);

struct CapTimer {
    GarnetDriver       *driver;   // retained for the cap timer's lifetime
    IOWorkLoop         *workLoop;
    IOTimerEventSource *timer;
};

struct SeqState {
    IOLock   *lock;
    uint32_t  holdHeld;        // 1 -> 0 via garnetboot::release_once only
    uint32_t  stateAtomic;     // garnetboot::State mirror for lockless link_admits
    uint32_t  accelUnavailable; // 1 once hold releases in a non-Armed terminal state
    garnetboot::State  state;
    garnetboot::Reason reason;
    garnetboot::Reason preRegReason;
    uint64_t  tHoldStartNs;
    uint64_t  msReady;
    uint64_t  msFbPeer;
    uint64_t  msAgdc;
    uint64_t  msMatch;
    uint64_t  msArm;
    uint64_t  msHold;
    uint32_t  pipes;
    uint32_t  accelDone;
    uint32_t  accelOk;
    uint32_t  cancelReq;
    uint32_t  threadRunning;
    CapTimer *cap;
    int       wakeEvent;
    int       doneEvent;
};

SeqState gSeq {};
CapTimer *gActiveCap { nullptr };

uint64_t now_ns() {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

uint64_t elapsed_ms_since(uint64_t startNs) {
    const uint64_t cur = now_ns();
    return cur >= startNs ? (cur - startNs) / 1000000ull : 0ull;
}

void ensure_lock() {
    if (gSeq.lock) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, &gSeq.lock)) IOLockFree(l);
}

void set_state_locked(garnetboot::State st, garnetboot::Reason r) {
    gSeq.state = st;
    gSeq.reason = r;
    __atomic_store_n(&gSeq.stateAtomic, static_cast<uint32_t>(st), __ATOMIC_RELEASE);
}

// Synchronously cancel and drain the IOTimerEventSource cap timer on its serialized
// IOWorkLoop (never freeing timer resources from inside the callback itself).
void disarm_cap() {
    if (!gSeq.lock) return;
    IOLockLock(gSeq.lock);
    CapTimer *c = gSeq.cap;
    gSeq.cap = nullptr;
    IOLockUnlock(gSeq.lock);
    if (!c) return;
    __atomic_store_n(&gActiveCap, static_cast<CapTimer *>(nullptr), __ATOMIC_RELEASE);
    if (c->timer) {
        c->timer->cancelTimeout();
        c->timer->disable();
        if (c->workLoop) c->workLoop->removeEventSource(c->timer);
        c->timer->release();
        c->timer = nullptr;
    }
    if (c->workLoop) {
        c->workLoop->release();
        c->workLoop = nullptr;
    }
    if (c->driver) {
        c->driver->release();
        c->driver = nullptr;
    }
    IOFree(c, sizeof(CapTimer));
}

struct TimingsSnap {
    garnetboot::State  state;
    garnetboot::Reason reason;
    uint64_t msReady, msFbPeer, msAgdc, msMatch, msArm, msHold;
    uint32_t pipes;
};

void publish_status(GarnetDriver *d, const TimingsSnap &t) {
    if (!d) return;
    d->setProperty("Garnet,BootState", garnetboot::state_token(t.state));
    d->setProperty("Garnet,BootReason", garnetboot::reason_token(t.reason));
    OSDictionary *dict = OSDictionary::withCapacity(7);
    if (!dict) return;
    const char *keys[7] = { "msReady", "msFbPeer", "msAgdc", "msMatch", "msArm", "msHold", "pipes" };
    const uint64_t vals[7] = { t.msReady, t.msFbPeer, t.msAgdc, t.msMatch, t.msArm, t.msHold, t.pipes };
    bool ok = true;
    for (unsigned i = 0; ok && i < 7u; ++i) {
        OSNumber *n = OSNumber::withNumber(vals[i], 64);
        ok = n && dict->setObject(keys[i], n);
        if (n) n->release();
    }
    if (ok) d->setProperty("Garnet,BootTimings", dict);
    dict->release();
}

// Transition to a terminal state, publish properties, and release adjustBusy once.
void finish_hold(GarnetDriver *d, garnetboot::State finalState, garnetboot::Reason finalReason) {
    garnet_accel_link::withdraw_offer(d);
    const bool wonRelease = garnetboot::release_once(&gSeq.holdHeld);
    TimingsSnap snap {};
    if (gSeq.lock) {
        IOLockLock(gSeq.lock);
        if (wonRelease || gSeq.state == garnetboot::State::Holding || gSeq.state == garnetboot::State::Linking) {
            set_state_locked(finalState, finalReason);
            gSeq.msHold = elapsed_ms_since(gSeq.tHoldStartNs);
        }
        snap.state    = gSeq.state;
        snap.reason   = gSeq.reason;
        snap.msReady  = gSeq.msReady;
        snap.msFbPeer = gSeq.msFbPeer;
        snap.msAgdc   = gSeq.msAgdc;
        snap.msMatch  = gSeq.msMatch;
        snap.msArm    = gSeq.msArm;
        snap.msHold   = gSeq.msHold;
        snap.pipes    = gSeq.pipes;
        IOLockWakeup(gSeq.lock, &gSeq.wakeEvent, false);
        IOLockUnlock(gSeq.lock);
    } else {
        snap.state = finalState;
        snap.reason = finalReason;
    }
    publish_status(d, snap);
    if (wonRelease) {
        if (snap.state != garnetboot::State::Armed) {
            __atomic_store_n(&gSeq.accelUnavailable, 1u, __ATOMIC_RELEASE);
            garnet_primary_fb_notify_accel_unavailable(d);
        }
        if (d) {
            d->adjustBusy(-1);
            BTLOG("state=%s reason=%s msReady=%llu msFbPeer=%llu msAgdc=%llu msMatch=%llu msArm=%llu msHold=%llu pipes=%u",
                  garnetboot::state_token(snap.state), garnetboot::reason_token(snap.reason),
                  (unsigned long long)snap.msReady, (unsigned long long)snap.msFbPeer,
                  (unsigned long long)snap.msAgdc, (unsigned long long)snap.msMatch,
                  (unsigned long long)snap.msArm, (unsigned long long)snap.msHold,
                  (unsigned)snap.pipes);
        }
    }
}

void cap_timer_action(OSObject *, IOTimerEventSource *) {
    CapTimer *c = __atomic_load_n(&gActiveCap, __ATOMIC_ACQUIRE);
    if (c && c->driver) {
        // Release only if still held; otherwise the boot thread or cancel already released.
        if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u) {
            finish_hold(c->driver, garnetboot::State::Failed, garnetboot::Reason::HoldTimeout);
        }
    }
}

bool stopped_or_capped() {
    if (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u) return true;
    if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u) return true;
    return false;
}

uint32_t bounded_wait_ms(uint32_t stepMs) {
    const uint64_t elapsed = elapsed_ms_since(gSeq.tHoldStartNs);
    if (garnetboot::step_fits_cap(elapsed, stepMs, kActiveHoldCapMs)) return stepMs;
    if (elapsed >= static_cast<uint64_t>(kActiveHoldCapMs)) return 0u;
    return static_cast<uint32_t>(static_cast<uint64_t>(kActiveHoldCapMs) - elapsed);
}

void sleep_slice_ms(uint32_t ms) {
    if (!gSeq.lock || ms == 0u) return;
    AbsoluteTime deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    IOLockLock(gSeq.lock);
    if (!stopped_or_capped() && gSeq.accelDone == 0u) {
        (void)IOLockSleepDeadline(gSeq.lock, &gSeq.wakeEvent, deadline, THREAD_UNINT);
    }
    IOLockUnlock(gSeq.lock);
}

bool wait_primary_fb_peer(uint32_t budgetMs) {
    const uint64_t t0 = now_ns();
    for (;;) {
        if (stopped_or_capped()) return false;
        IOService *fb = nullptr;
        if (rdna4_display_primary(&fb)) {
            if (fb) fb->release();
            return true;
        }
        if (fb) fb->release();
        const uint64_t spent = elapsed_ms_since(t0);
        if (spent >= budgetMs) return false;
        const uint32_t rem = static_cast<uint32_t>(budgetMs - spent);
        sleep_slice_ms(rem < kPollSliceMs ? rem : kPollSliceMs);
    }
}

bool wait_wrangler(uint32_t budgetMs) {
    const uint64_t t0 = now_ns();
    for (;;) {
        if (stopped_or_capped()) return false;
        OSDictionary *m = IOService::serviceMatching("AppleGPUWrangler");
        IOService *w = m ? IOService::waitForMatchingService(m, 0) : nullptr;
        if (m) m->release();
        if (w) {
            w->release();
            return true;
        }
        const uint64_t spent = elapsed_ms_since(t0);
        if (spent >= budgetMs) return false;
        const uint32_t rem = static_cast<uint32_t>(budgetMs - spent);
        sleep_slice_ms(rem < kPollSliceMs ? rem : kPollSliceMs);
    }
}

bool wait_accel_done(uint32_t budgetMs, bool *outOk) {
    const uint64_t t0 = now_ns();
    for (;;) {
        IOLockLock(gSeq.lock);
        if (gSeq.accelDone != 0u) {
            if (outOk) *outOk = (gSeq.accelOk != 0u);
            IOLockUnlock(gSeq.lock);
            return true;
        }
        if (stopped_or_capped()) {
            IOLockUnlock(gSeq.lock);
            return false;
        }
        const uint64_t spent = elapsed_ms_since(t0);
        if (spent >= budgetMs) {
            IOLockUnlock(gSeq.lock);
            return false;
        }
        const uint32_t rem = static_cast<uint32_t>(budgetMs - spent);
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(rem < kPollSliceMs ? rem : kPollSliceMs, kMillisecondScale, &deadline);
        (void)IOLockSleepDeadline(gSeq.lock, &gSeq.wakeEvent, deadline, THREAD_UNINT);
        IOLockUnlock(gSeq.lock);
    }
}

garnetboot::Pre read_precheck(GarnetDriver *d) {
    garnetboot::Pre p {};
    uint32_t mv = 0, av = 0, m6v = 0;
    const bool mp = PE_parse_boot_argn("garnet-metal", &mv, sizeof(mv));
    const bool ap = PE_parse_boot_argn("garnet-aux", &av, sizeof(av));
    const bool m6p = PE_parse_boot_argn("garnet-m6", &m6v, sizeof(m6v));
    const amdgpu::BringupContext *ctx = d ? d->bringupContext() : nullptr;
    const amdgpu::NativeS1bState &s1b = amdgpu::native_s1b_state();
    p.metalOn   = garnetboot::on_unless_zero(mp, mv);
    p.stageFull = ctx != nullptr && ctx->reached >= amdgpu::BringupStage::ComputeDispatch;
    p.s1bOk     = (s1b.gate == rdna4native::kGateOn) && s1b.ran && s1b.positivePass && !s1b.stopped;
    p.hung      = amdgpu::n1c_hung();
    p.auxOn     = garnetboot::on_unless_zero(ap, av);
    p.dispNub   = GarnetDisplayNub::anyPublished();
    p.m6        = garnetboot::m6_preboot_override(m6p, m6v);
    return p;
}

void boot_thread_main(void *arg, wait_result_t) {
    GarnetDriver *d = static_cast<GarnetDriver *>(arg);
    garnetboot::State finalState = garnetboot::State::Failed;
    garnetboot::Reason finalReason = garnetboot::Reason::AccelTimeout;

    do {
        if (stopped_or_capped()) {
            finalState = garnetboot::State::Failed;
            finalReason = __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) ? garnetboot::Reason::Stopped : garnetboot::Reason::HoldTimeout;
            break;
        }

        const garnetboot::Reason pre = garnetboot::precheck(read_precheck(d));
        if (pre != garnetboot::Reason::None) {
            finalState = garnetboot::State::Skipped;
            finalReason = pre;
            break;
        }

        const bool dispOn = garnetboot::display_boot_enabled(rdna4disp_latched_on(), d && d->hasConsoleFramebuffer());
#if GARNET_BOOTKC_LATEBIND
        // Wait for deferred SystemKernelExtensions.kc late-binding before checking
        // primary framebuffer or accelerator readiness.
        {
            const uint32_t lbBudget = bounded_wait_ms(garnet_latebind::kDeferredTimeoutMs);
            garnet_latebind::LateBindStatus lbStatus = garnet_latebind::LateBindStatus::kDisabled;
            const bool settled = lbBudget > 0u && garnet_latebind::wait_until_settled(lbBudget, &lbStatus);
            if (!settled || lbStatus != garnet_latebind::LateBindStatus::kOk) {
                BTLOG("bootkc late-bind did not arm (settled=%u status=%s)",
                      settled ? 1u : 0u, garnet_latebind::status_name(lbStatus));
                finalState = garnetboot::State::Failed;
                finalReason = __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) ? garnetboot::Reason::Stopped
                            : (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u ? garnetboot::Reason::HoldTimeout : garnetboot::Reason::NoFramebuffer);
                break;
            }
            // Demand-load BootKC org.garnet.accel now that SysKC families are resident.
            const OSReturn arc = OSKextLoadKextWithIdentifier(kAccelBundleId);
            BTLOG("bootkc late-bind armed; KPI load %s -> %#x", kAccelBundleId, (unsigned)arc);
        }
#endif
        if (dispOn) {
            const uint64_t tFb = now_ns();
            const uint32_t fbBudget = bounded_wait_ms(garnetboot::kFbWaitMs);
            const bool fbOk = fbBudget > 0u && wait_primary_fb_peer(fbBudget);
            IOLockLock(gSeq.lock);
            gSeq.msFbPeer = elapsed_ms_since(tFb);
            IOLockUnlock(gSeq.lock);
            if (!fbOk) {
                finalState = garnetboot::State::Failed;
                finalReason = __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) ? garnetboot::Reason::Stopped
                            : (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u ? garnetboot::Reason::HoldTimeout : garnetboot::Reason::NoFramebuffer);
                break;
            }

            const uint64_t tAgdc = now_ns();
            const uint32_t wrBudget = bounded_wait_ms(garnetboot::kWranglerWaitMs);
            const bool wrOk = wrBudget > 0u && wait_wrangler(wrBudget);
            if (!wrOk) {
                IOLockLock(gSeq.lock);
                gSeq.msAgdc = elapsed_ms_since(tAgdc);
                IOLockUnlock(gSeq.lock);
                finalState = garnetboot::State::Failed;
                finalReason = __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) ? garnetboot::Reason::Stopped
                            : (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u ? garnetboot::Reason::HoldTimeout : garnetboot::Reason::NoWrangler);
                break;
            }
            uint64_t agdcOut[13] = { 0 };
            uint32_t agdcSt = rdna4_agdc_native_control(1ull, agdcOut, 13u);
            if (agdcSt == rdna4agdc::kNoFamily && !stopped_or_capped()) {
                const OSReturn frc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAcceleratorFamily2");
                BTLOG("KPI family load for AGDC -> %#x", (unsigned)frc);
                agdcSt = rdna4_agdc_native_control(1ull, agdcOut, 13u);
                if (agdcSt == rdna4agdc::kNoFamily && !stopped_or_capped()) {
                    const OSReturn arc = OSKextLoadKextWithIdentifier(kAccelBundleId);
                    BTLOG("KPI accel load for AGDC -> %#x", (unsigned)arc);
                    agdcSt = rdna4_agdc_native_control(1ull, agdcOut, 13u);
                }
            }
            IOLockLock(gSeq.lock);
            gSeq.msAgdc = elapsed_ms_since(tAgdc);
            IOLockUnlock(gSeq.lock);
            if (agdcSt != rdna4agdc::kPublished && agdcSt != rdna4agdc::kAlready) {
                BTLOG("AGDC publish failed: status %u (%s)", (unsigned)agdcSt, rdna4agdc::status_name(agdcSt));
                finalState = garnetboot::State::Failed;
                finalReason = garnetboot::Reason::Agdc;
                break;
            }
        }

        if (stopped_or_capped()) {
            finalState = garnetboot::State::Failed;
            finalReason = __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) ? garnetboot::Reason::Stopped : garnetboot::Reason::HoldTimeout;
            break;
        }

        // Open linking window and trigger async matching on the IOPCIDevice.
        const uint64_t tMatch = now_ns();
        IOLockLock(gSeq.lock);
        if (gSeq.cancelReq == 0u && __atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u) {
            set_state_locked(garnetboot::State::Linking, garnetboot::Reason::None);
        }
        IOLockUnlock(gSeq.lock);

        if (!garnet_boot_linking()) {
            finalState = garnetboot::State::Failed;
            finalReason = __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) ? garnetboot::Reason::Stopped : garnetboot::Reason::HoldTimeout;
            break;
        }

        const IOReturn offerRc = garnet_accel_link::offer(d);
        if (offerRc != kIOReturnSuccess) {
            finalState = garnetboot::State::Failed;
            finalReason = garnetboot::Reason::AccelTimeout;
            break;
        }

        bool accelOk = false;
        const uint32_t w1 = bounded_wait_ms(garnetboot::kAccelWaitMs);
        bool done = w1 > 0u && wait_accel_done(w1, &accelOk);
        if (!done && !stopped_or_capped()) {
            const uint32_t w2 = bounded_wait_ms(
                garnetboot::accel_load_wait_ms(GARNET_BOOTKC_LATEBIND != 0));
            if (w2 > 0u) {
                const OSReturn lrc = OSKextLoadKextWithIdentifier(kAccelBundleId);
                BTLOG("KPI kext load fallback for %s -> %#x (wait=%u ms)",
                      kAccelBundleId, (unsigned)lrc, (unsigned)w2);
                garnet_accel_link::rematch(d);
                done = wait_accel_done(w2, &accelOk);
            }
        }

        IOLockLock(gSeq.lock);
        gSeq.msMatch = elapsed_ms_since(tMatch);
        const garnetboot::Reason preReason = gSeq.preRegReason;
        IOLockUnlock(gSeq.lock);

        if (done && accelOk) {
            finalState = garnetboot::terminal_ready_state(dispOn);
            finalReason = garnetboot::Reason::None;
        } else if (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u) {
            finalState = garnetboot::State::Failed;
            finalReason = garnetboot::Reason::Stopped;
        } else if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u) {
            finalState = garnetboot::State::Failed;
            finalReason = garnetboot::Reason::HoldTimeout;
        } else if (done && preReason != garnetboot::Reason::None) {
            finalState = garnetboot::State::Failed;
            finalReason = preReason;
        } else {
            finalState = garnetboot::State::Failed;
            finalReason = garnetboot::Reason::AccelTimeout;
        }
    } while (false);

    finish_hold(d, finalState, finalReason);
    disarm_cap();

    // After primary display + AGDC + GarnetAccel arm cleanly and the boot hold is released,
    // trigger bounded non-blocking automatic secondary display bringup (default ON; inert when garnet-dual-display=0).
    if (d && finalState == garnetboot::State::Armed &&
        __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) == 0u) {
        rdna4dcn::autoBringupSecondary(d);
    }

    IOLockLock(gSeq.lock);
    gSeq.threadRunning = 0u;
    IOLockWakeup(gSeq.lock, &gSeq.doneEvent, false);
    IOLockUnlock(gSeq.lock);

    if (d) d->release();
}

} // namespace

void garnet_boot_hold(GarnetDriver *d) {
    if (!d) return;
    ensure_lock();
    if (!gSeq.lock) return;

    const uint64_t t0 = now_ns();
    IOLockLock(gSeq.lock);
    gSeq.tHoldStartNs = t0;
    gSeq.msReady = 0;
    gSeq.msFbPeer = 0;
    gSeq.msAgdc = 0;
    gSeq.msMatch = 0;
    gSeq.msArm = 0;
    gSeq.msHold = 0;
    gSeq.pipes = 0;
    gSeq.accelDone = 0;
    gSeq.accelOk = 0;
    gSeq.preRegReason = garnetboot::Reason::None;
    __atomic_store_n(&gSeq.cancelReq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.accelUnavailable, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.holdHeld, 1u, __ATOMIC_RELEASE);
    set_state_locked(garnetboot::State::Holding, garnetboot::Reason::None);
    IOLockUnlock(gSeq.lock);

    d->setProperty("Garnet,BootState", garnetboot::state_token(garnetboot::State::Holding));
    d->setProperty("Garnet,BootReason", garnetboot::reason_token(garnetboot::Reason::None));
    d->adjustBusy(1);

    CapTimer *c = static_cast<CapTimer *>(IOMalloc(sizeof(CapTimer)));
    if (c) {
        bzero(c, sizeof(CapTimer));
        c->workLoop = IOWorkLoop::workLoop();
        if (c->workLoop) {
            c->timer = IOTimerEventSource::timerEventSource(c->workLoop, &cap_timer_action);
        }
        if (!c->workLoop || !c->timer || c->workLoop->addEventSource(c->timer) != kIOReturnSuccess) {
            if (c->timer) { c->timer->release(); c->timer = nullptr; }
            if (c->workLoop) { c->workLoop->release(); c->workLoop = nullptr; }
            IOFree(c, sizeof(CapTimer));
            c = nullptr;
        } else {
            d->retain();
            c->driver = d;
        }
    }
    if (!c) {
        BTLOG("failed to allocate %u ms hold cap timer; releasing busy hold immediately", (unsigned)kActiveHoldCapMs);
        finish_hold(d, garnetboot::State::Failed, garnetboot::Reason::HoldTimeout);
        return;
    }

    IOLockLock(gSeq.lock);
    gSeq.cap = c;
    IOLockUnlock(gSeq.lock);

    __atomic_store_n(&gActiveCap, c, __ATOMIC_RELEASE);
    c->timer->enable();
    (void)c->timer->setTimeoutMS(kActiveHoldCapMs);
}

void garnet_boot_run(GarnetDriver *d) {
    if (!d || !gSeq.lock) return;
    if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u) return;

    IOLockLock(gSeq.lock);
    gSeq.msReady = now_ns() / 1000000ull;
    gSeq.threadRunning = 1u;
    IOLockUnlock(gSeq.lock);

    d->retain();   // owned by boot_thread_main until exit
    thread_t th = nullptr;
    const kern_return_t kr = kernel_thread_start(&boot_thread_main, d, &th);
    if (kr != KERN_SUCCESS) {
        IOLockLock(gSeq.lock);
        gSeq.threadRunning = 0u;
        IOLockUnlock(gSeq.lock);
        BTLOG("kernel_thread_start failed (%#x); releasing busy hold", (unsigned)kr);
        finish_hold(d, garnetboot::State::Failed, garnetboot::Reason::Stopped);
        disarm_cap();
        d->release();
        return;
    }
    thread_deallocate(th);
}

void garnet_boot_cancel(GarnetDriver *d) {
    if (!gSeq.lock) {
        __atomic_store_n(&gSeq.accelUnavailable, 1u, __ATOMIC_RELEASE);
        garnet_primary_fb_notify_accel_unavailable(d);
        return;
    }
    __atomic_store_n(&gSeq.cancelReq, 1u, __ATOMIC_RELEASE);

    IOLockLock(gSeq.lock);
    IOLockWakeup(gSeq.lock, &gSeq.wakeEvent, false);
    if (gSeq.threadRunning != 0u) {
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(kCancelWaitMs, kMillisecondScale, &deadline);
        while (gSeq.threadRunning != 0u) {
            const int wr = IOLockSleepDeadline(gSeq.lock, &gSeq.doneEvent, deadline, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT) break;
        }
    }
    IOLockUnlock(gSeq.lock);

    if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u) {
        finish_hold(d, garnetboot::State::Failed, garnetboot::Reason::Stopped);
    } else if (static_cast<garnetboot::State>(__atomic_load_n(&gSeq.stateAtomic, __ATOMIC_ACQUIRE)) !=
                   garnetboot::State::Armed &&
               __atomic_load_n(&gSeq.accelUnavailable, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&gSeq.accelUnavailable, 1u, __ATOMIC_RELEASE);
        garnet_primary_fb_notify_accel_unavailable(d);
    }
    disarm_cap();
    rdna4dcn::autoSecondaryShutdown();
}

bool garnet_boot_linking(void) {
    const auto s = static_cast<garnetboot::State>(__atomic_load_n(&gSeq.stateAtomic, __ATOMIC_ACQUIRE));
    const bool held = __atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u;
    return garnetboot::link_admits(s, held);
}

bool garnet_boot_accel_unavailable(void) {
    return __atomic_load_n(&gSeq.accelUnavailable, __ATOMIC_ACQUIRE) != 0u;
}

void garnet_boot_on_accel_started(bool ok) {
    if (!gSeq.lock) return;
    IOLockLock(gSeq.lock);
    gSeq.accelOk = ok ? 1u : 0u;
    gSeq.accelDone = 1u;
    IOLockWakeup(gSeq.lock, &gSeq.wakeEvent, false);
    IOLockUnlock(gSeq.lock);
}

void garnet_boot_note_pre_register(garnetboot::Reason failReason, uint64_t msArm, uint32_t pipes) {
    if (!gSeq.lock) return;
    IOLockLock(gSeq.lock);
    gSeq.preRegReason = failReason;
    gSeq.msArm = msArm;
    gSeq.pipes = pipes;
    IOLockUnlock(gSeq.lock);
}
