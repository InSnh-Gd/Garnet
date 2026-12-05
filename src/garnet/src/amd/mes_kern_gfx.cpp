// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// mes_kern_gfx.cpp: Kernel-managed per-session MES GFX hardware queue wiring,
// GFXOFF idle-unmap coordination, and S3/RunPM quiesce/resume lifecycle.

#include "mes_kern_gfx.hpp"
#include "mes_kern_gfx_pure.h"
#include "amdgpu_init.h"
#include "amdgpu_mes.h"

#include <IOKit/IOLocks.h>

namespace amdgpu {

namespace {

IOLock                    *gMesKernGfxLock { nullptr };
mes_kern_gfx::Manager      gMesKernGfxMgr  {};

void ensure_mes_kern_gfx_lock() {
    if (__atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE) != nullptr) return;
    IOLock *lk = IOLockAlloc();
    if (!lk) return;
    if (!OSCompareAndSwapPtr(nullptr, lk, &gMesKernGfxLock)) {
        IOLockFree(lk);
    }
}

} // namespace

void mes_kern_gfx_init(BringupContext &ctx, uint64_t parkRootPa) {
    ensure_mes_kern_gfx_lock();
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    gMesKernGfxMgr.init(parkRootPa, ctx.mes.inited);
    if (lk) IOLockUnlock(lk);
}

void mes_kern_gfx_shutdown(BringupContext &ctx) {
    (void)mes_kern_gfx_s3_quiesce(ctx);
}

bool mes_kern_gfx_any_in_flight() {
    return gMesKernGfxMgr.any_in_flight();
}

bool mes_kern_gfx_unmap_idle_for_gfxoff(BringupContext &ctx) {
    if (!ctx.mes.inited || !ctx.dev) return true;
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    const bool ok = gMesKernGfxMgr.unmap_idle_for_gfxoff(
        [&](uint32_t /*idx*/, uint64_t doorbellOff) -> bool {
            if (doorbellOff == 0ull) return true;
            return mes_remove_hw_queue_flags(*ctx.dev, ctx.mes, /*GFX*/ 0u, 0u, 0u,
                                             static_cast<uint32_t>(doorbellOff), 0u) == kIOReturnSuccess;
        });
    if (lk) IOLockUnlock(lk);
    return ok;
}

bool mes_kern_gfx_session_affected_by_reset(uint32_t sessionId) {
    return gMesKernGfxMgr.session_affected_by_reset(sessionId);
}

uint32_t mes_kern_gfx_s3_quiesce(BringupContext &ctx) {
    if (!ctx.mes.inited || !ctx.dev) return 0u;
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    const uint32_t n = gMesKernGfxMgr.quiesce_for_sleep(
        [&](uint32_t /*idx*/, uint64_t doorbellOff) -> bool {
            if (doorbellOff == 0ull) return true;
            return mes_remove_hw_queue_flags(*ctx.dev, ctx.mes, /*GFX*/ 0u, 0u, 0u,
                                             static_cast<uint32_t>(doorbellOff), 0u) == kIOReturnSuccess;
        });
    if (lk) IOLockUnlock(lk);
    return n;
}

void mes_kern_gfx_s3_resume(BringupContext &ctx) {
    (void)ctx;
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    gMesKernGfxMgr.resume_from_sleep();
    if (lk) IOLockUnlock(lk);
}

} // namespace amdgpu
