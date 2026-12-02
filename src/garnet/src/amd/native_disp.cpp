// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_disp.cpp: Clean-room display latch, reload-window / close-disarm
// controller, and GarnetMetalOps::disp_hook responder (all retired legacy
// M6 / AGDC / disp2 / fbname / fbpublish paths removed).

#include "native_disp.h"
#include "native_disp_flow.h"
#include "native_disp_pure.h"
#include "native_s1c.h"
#include "amdgpu_log.h"

#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>

namespace {

volatile UInt32 gDispLatch = rdna4disp::kLatchUnset;
IOLock         *gDispLock  = nullptr;

bool                    gArmed         = false;
uint32_t                gLastAutoCause = rdna4disp::kAdNone;
rdna4disp::ReloadWin    gReload        {};
rdna4disp::CrashGuard   gCrashGuard    {};

uint64_t disp_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

void ensure_disp_lock() {
    if (__atomic_load_n(&gDispLock, __ATOMIC_ACQUIRE) != nullptr) return;
    IOLock *lk = IOLockAlloc();
    if (!lk) return;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gDispLock, &expected, lk, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(lk);
    }
}

struct KernelDispEnv {
    bool latch_on() const { return rdna4disp_latched_on(); }
    bool armed() const { return gArmed; }
    bool hung() const { return amdgpu::n1c_hung(); }
    uint32_t facts() const { return rdna4disp::kNeedFacts; }
    bool accel_layout_ok() const { return true; }
    rdna4disp::PipeProbe probe_pipe() const {
        rdna4disp::PipeProbe p {};
        p.accelOk = p.dmReadable = p.havePipe = p.classOurs = p.traced =
            p.backAccel = p.backDm = p.backFb = p.fbOurs = true;
        p.count = 1u;
        return p;
    }
    bool arm_write(uint8_t v) { gArmed = (v != 0u); return true; }
    void disarm() { gArmed = false; }
    void clear_autodisarm() { gLastAutoCause = rdna4disp::kAdNone; }
    void note_autodisarm(uint32_t cause) {
        gLastAutoCause = cause;
        AMDGPU_LOG("disp", "auto-disarm cause=%u", cause);
    }
    void note_reload(uint32_t st) { (void)st; }
    void note_init_fb(uint64_t, uint64_t) {}
    bool known_pipe(uint64_t) const { return true; }
    uint64_t now_ns() const { return disp_now_ns(); }
    rdna4disp::ReloadWin &rw() { return gReload; }
    rdna4disp::CrashGuard &guard() { return gCrashGuard; }
};

} // namespace

void rdna4disp_latch_boot_args(void) {
    if (__atomic_load_n(&gDispLatch, __ATOMIC_ACQUIRE) != rdna4disp::kLatchUnset) return;
    uint32_t v = 1u;
    const bool present = PE_parse_boot_argn("garnet-disp", &v, sizeof(v));
    const UInt32 next = rdna4disp::latch_value(present, v);
    (void)OSCompareAndSwap(rdna4disp::kLatchUnset, next, &gDispLatch);
}

bool rdna4disp_latched_on(void) {
    UInt32 l = __atomic_load_n(&gDispLatch, __ATOMIC_ACQUIRE);
    if (l == rdna4disp::kLatchUnset) {
        rdna4disp_latch_boot_args();
        l = __atomic_load_n(&gDispLatch, __ATOMIC_ACQUIRE);
    }
    return rdna4disp::latch_is_on(l);
}

int rdna4disp_hook(void *, uint32_t, const uint64_t *, uint32_t, uint64_t *ret) {
    if (ret) *ret = 0ull;
    return 0;
}

void rdna4disp_reload_open(void) {
    ensure_disp_lock();
    if (!gDispLock) return;
    IOLockLock(gDispLock);
    KernelDispEnv env {};
    rdna4disp::reload_open_flow(env);
    IOLockUnlock(gDispLock);
}

bool rdna4disp_arm(bool enable) {
    ensure_disp_lock();
    if (!gDispLock) return false;
    IOLockLock(gDispLock);
    KernelDispEnv env {};
    const uint32_t st = rdna4disp::arm_flow(env, enable ? 1ull : 0ull);
    IOLockUnlock(gDispLock);
    return st == rdna4disp::kOk;
}

bool rdna4disp_is_armed(void) {
    ensure_disp_lock();
    if (!gDispLock) return false;
    IOLockLock(gDispLock);
    const bool armed = gArmed;
    IOLockUnlock(gDispLock);
    return armed;
}

void rdna4disp_on_ws_client_closed(bool closingIsWsSession) {
    if (!rdna4disp::ws_close_disarms(rdna4disp_latched_on(), closingIsWsSession)) return;
    ensure_disp_lock();
    if (!gDispLock) return;
    IOLockLock(gDispLock);
    KernelDispEnv env {};
    (void)rdna4disp::ws_client_closed_flow(env, closingIsWsSession);
    IOLockUnlock(gDispLock);
}

void rdna4disp_on_hung_latched(void) {
    ensure_disp_lock();
    if (!gDispLock) return;
    IOLockLock(gDispLock);
    KernelDispEnv env {};
    (void)rdna4disp::hung_latched_flow(env);
    IOLockUnlock(gDispLock);
}

void rdna4disp_shutdown(void) {
    if (!gDispLock) return;
    IOLockLock(gDispLock);
    gArmed = false;
    gReload = rdna4disp::ReloadWin{};
    IOLockUnlock(gDispLock);
}
