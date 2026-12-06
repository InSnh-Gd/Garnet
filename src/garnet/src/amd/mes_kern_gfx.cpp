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
#include <libkern/OSAtomic.h>

namespace amdgpu {

namespace {

IOLock                    *gMesKernGfxLock { nullptr };
mes_kern_gfx::Manager      gMesKernGfxMgr  {};

struct UnmapSnap {
    uint32_t idx;
    uint32_t sessionId;
    uint64_t doorbellOffset;
};

inline bool mes_gfx_pipe_ready(const BringupContext &ctx) {
    return ctx.mes.pipe[0].inited && ctx.mes.pipe[0].enabled;
}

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
    gMesKernGfxMgr.init(parkRootPa, mes_gfx_pipe_ready(ctx));
    if (lk) IOLockUnlock(lk);
}

void mes_kern_gfx_shutdown(BringupContext &ctx) {
    (void)mes_kern_gfx_s3_quiesce(ctx);
}

bool mes_kern_gfx_any_in_flight() {
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    const bool busy = gMesKernGfxMgr.any_in_flight();
    if (lk) IOLockUnlock(lk);
    return busy;
}

bool mes_kern_gfx_unmap_idle_for_gfxoff(BringupContext &ctx) {
    if (!mes_gfx_pipe_ready(ctx) || !ctx.dev) return true;
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    UnmapSnap snaps[mes_kern_gfx::kMaxDynamicQueues] {};
    uint32_t nSnaps = 0u;
    if (lk) IOLockLock(lk);
    if (gMesKernGfxMgr.any_in_flight()) {
        if (lk) IOLockUnlock(lk);
        return false;
    }
    for (uint32_t i = 0u; i < mes_kern_gfx::kMaxDynamicQueues; ++i) {
        const auto &q = gMesKernGfxMgr.slots[i];
        if (q.state == mes_kern_gfx::QueueState::Mapped) {
            snaps[nSnaps++] = UnmapSnap{ i, q.sessionId, q.doorbellOffset };
        }
    }
    if (lk) IOLockUnlock(lk);
    if (nSnaps == 0u) return true;

    // Issue MES REMOVE_QUEUE outside gMesKernGfxLock to avoid lock-order inversion
    // with ScopedGfxOffGuard -> SmuSeq.
    bool removed[mes_kern_gfx::kMaxDynamicQueues] {};
    bool allRemoved = true;
    for (uint32_t k = 0u; k < nSnaps; ++k) {
        const bool ok = (snaps[k].doorbellOffset == 0ull) ||
                        (mes_remove_hw_queue_flags(*ctx.dev, ctx.mes, /*GFX*/ 0u, 0u, 0u,
                                                   static_cast<uint32_t>(snaps[k].doorbellOffset), 0u) == kIOReturnSuccess);
        removed[k] = ok;
        if (!ok) allRemoved = false;
    }

    if (lk) IOLockLock(lk);
    for (uint32_t k = 0u; k < nSnaps; ++k) {
        if (!removed[k]) continue;
        auto &q = gMesKernGfxMgr.slots[snaps[k].idx];
        if (q.state == mes_kern_gfx::QueueState::Mapped &&
            q.sessionId == snaps[k].sessionId &&
            !q.has_in_flight()) {
            q.state = mes_kern_gfx::QueueState::Unmapped;
        }
    }
    const bool ready = allRemoved && !gMesKernGfxMgr.any_in_flight() && (gMesKernGfxMgr.mapped_count() == 0u);
    if (lk) IOLockUnlock(lk);
    return ready;
}

bool mes_kern_gfx_session_affected_by_reset(uint32_t sessionId) {
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    const bool affected = gMesKernGfxMgr.session_affected_by_reset(sessionId);
    if (lk) IOLockUnlock(lk);
    return affected;
}

uint32_t mes_kern_gfx_s3_quiesce(BringupContext &ctx) {
    if (!mes_gfx_pipe_ready(ctx) || !ctx.dev) return 0u;
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    UnmapSnap snaps[mes_kern_gfx::kMaxDynamicQueues] {};
    uint32_t nSnaps = 0u;
    if (lk) IOLockLock(lk);
    gMesKernGfxMgr.suspended = true;
    for (uint32_t i = 0u; i < mes_kern_gfx::kMaxDynamicQueues; ++i) {
        const auto &q = gMesKernGfxMgr.slots[i];
        if (q.state == mes_kern_gfx::QueueState::Mapped) {
            snaps[nSnaps++] = UnmapSnap{ i, q.sessionId, q.doorbellOffset };
        }
    }
    if (lk) IOLockUnlock(lk);
    if (nSnaps == 0u) return 0u;

    bool removed[mes_kern_gfx::kMaxDynamicQueues] {};
    for (uint32_t k = 0u; k < nSnaps; ++k) {
        removed[k] = (snaps[k].doorbellOffset == 0ull) ||
                     (mes_remove_hw_queue_flags(*ctx.dev, ctx.mes, /*GFX*/ 0u, 0u, 0u,
                                                static_cast<uint32_t>(snaps[k].doorbellOffset), 0u) == kIOReturnSuccess);
    }

    uint32_t unmapped = 0u;
    if (lk) IOLockLock(lk);
    for (uint32_t k = 0u; k < nSnaps; ++k) {
        if (!removed[k]) continue;
        auto &q = gMesKernGfxMgr.slots[snaps[k].idx];
        if (q.state == mes_kern_gfx::QueueState::Mapped &&
            q.sessionId == snaps[k].sessionId) {
            q.state = mes_kern_gfx::QueueState::Unmapped;
            ++unmapped;
        }
    }
    if (lk) IOLockUnlock(lk);
    return unmapped;
}

void mes_kern_gfx_s3_resume(BringupContext &ctx) {
    (void)ctx;
    IOLock *lk = __atomic_load_n(&gMesKernGfxLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    gMesKernGfxMgr.resume_from_sleep();
    if (lk) IOLockUnlock(lk);
}

} // namespace amdgpu
