// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_ring_gfx.cpp: KGQ GFX ring emission, unified n1c_submit/n1c_wait
// routing (GFX / Compute KCQ / VCN 5.0), user-fence GART slot management,
// IRQ-driven fence wakeups, and lock-free per-session/per-PID GPU busy-time
// accounting.

#include "garnet_submit_internal.hpp"
#include "garnet_vcn_ring.h"

namespace amdgpu {

volatile uint64_t *gfx_seq_slot() {
    if (!gCtx || !gCtx->cp.wb_cpu) return nullptr;
    return reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(gCtx->cp.wb_cpu) + kWbOffsetNativeSeq);
}

volatile uint64_t *kcq_seq_slot() {
    if (!gCtx || !gCtx->kcq.wb_cpu) return nullptr;
    return reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(gCtx->kcq.wb_cpu) + kWbOffsetComputeSeq);
}

uint64_t gfx_seq_read() {
    volatile uint64_t *slot = gfx_seq_slot();
    if (!slot) return __atomic_load_n(&gGfxRetired, __ATOMIC_ACQUIRE);
    sysmem_rmb();
    const uint64_t emitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    const uint64_t sample = retired_clamped(*slot, emitted);
    uint64_t cur = __atomic_load_n(&gGfxRetired, __ATOMIC_RELAXED);
    while (sample > cur &&
           !__atomic_compare_exchange_n(&gGfxRetired, &cur, sample, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    return sample > cur ? sample : cur;
}

uint64_t kcq_seq_read() {
    volatile uint64_t *slot = kcq_seq_slot();
    if (!slot) return __atomic_load_n(&gKcqRetired, __ATOMIC_ACQUIRE);
    sysmem_rmb();
    const uint64_t emitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    const uint64_t sample = retired_clamped(*slot, emitted);
    uint64_t cur = __atomic_load_n(&gKcqRetired, __ATOMIC_RELAXED);
    while (sample > cur &&
           !__atomic_compare_exchange_n(&gKcqRetired, &cur, sample, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    return sample > cur ? sample : cur;
}

void ring_note_submit_stamp(uint64_t seqno, uint32_t slot, uint64_t nowNs) {
    auto &e = gSubmitStamps[seqno & (kSubmitStampRing - 1u)];
    __atomic_store_n(&e.activeFlag, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&e.seqno, seqno, __ATOMIC_RELAXED);
    __atomic_store_n(&e.submitNs, nowNs, __ATOMIC_RELAXED);
    __atomic_store_n(&e.sessionSlot, slot, __ATOMIC_RELAXED);
    __atomic_store_n(&e.activeFlag, 1u, __ATOMIC_RELEASE);
}

void n1c_note_session_submit(uint32_t slot, uint32_t sessId, uint64_t nowAbs) {
    if (slot >= kMaxSessions || sessId == 0u) return;
    Session *s = gSlot[slot];
    if (!s || !s->open || s->id != sessId) return;
    __atomic_store_n(&s->lastSubmittedAbsTime, nowAbs, __ATOMIC_RELEASE);
}

void n1c_credit_session_gpu_time(uint32_t slot, uint32_t sessId, uint64_t deltaNs) {
    if (deltaNs == 0ull) return;
    __atomic_fetch_add(&gGpuTotalBusyNs, deltaNs, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gGpuBusyWindowNs, deltaNs, __ATOMIC_RELAXED);
    if (slot >= kMaxSessions || sessId == 0u) return;
    Session *s = gSlot[slot];
    if (!s || !s->open || s->id != sessId) return;
    __atomic_fetch_add(&s->accumulatedGpuTimeNs, deltaNs, __ATOMIC_RELAXED);
}

void account_retired_gfx(uint64_t retiredSeq, uint64_t nowNs) {
    (void)garnet_telem::account_retired_ring(
        gGfxAcct, gOwners, retiredSeq, nowNs,
        [](uint32_t slot, uint32_t sessId, uint64_t deltaNs) {
            n1c_credit_session_gpu_time(slot, sessId, deltaNs);
        });
}

void account_retired_kcq(uint64_t retiredSeq, uint64_t nowNs) {
    (void)garnet_telem::account_retired_ring(
        gKcqAcct, gKcqOwners, retiredSeq, nowNs,
        [](uint32_t slot, uint32_t sessId, uint64_t deltaNs) {
            n1c_credit_session_gpu_time(slot, sessId, deltaNs);
        });
}

bool n1c_read_session_gpu_time(const N1cRef &ref, uint64_t *outGpuNs) {
    if (!outGpuNs) return false;
    *outGpuNs = 0ull;
    if (ref.slot >= kMaxSessions || ref.id == 0u) return false;
    Session *s = gSlot[ref.slot];
    if (!s || !s->open || s->id != ref.id) return false;

    const uint64_t nowNs = n1c_now_ns();
    account_retired_gfx(gfx_seq_read(), nowNs);
    account_retired_kcq(kcq_seq_read(), nowNs);
    *outGpuNs = __atomic_load_n(&s->accumulatedGpuTimeNs, __ATOMIC_RELAXED);
    return true;
}

void n1c_read_gpu_utilization(uint32_t *outUtilPct, uint64_t *outTotalBusyNs) {
    const uint64_t nowNs = n1c_now_ns();
    account_retired_gfx(gfx_seq_read(), nowNs);
    account_retired_kcq(kcq_seq_read(), nowNs);

    const uint64_t totalBusy = __atomic_load_n(&gGpuTotalBusyNs, __ATOMIC_RELAXED);
    if (outTotalBusyNs) *outTotalBusyNs = totalBusy;
    if (outUtilPct) {
        uint64_t winStart = __atomic_load_n(&gGpuBusyWindowStartNs, __ATOMIC_RELAXED);
        if (winStart == 0ull || nowNs <= winStart) {
            __atomic_store_n(&gGpuBusyWindowStartNs, nowNs, __ATOMIC_RELAXED);
            *outUtilPct = n1c_rings_busy() ? 100u : 0u;
        } else {
            const uint64_t elapsed = nowNs - winStart;
            const uint64_t winBusy = __atomic_load_n(&gGpuBusyWindowNs, __ATOMIC_RELAXED);
            uint64_t pct = (elapsed > 0ull) ? ((winBusy * 100ull) / elapsed) : 0ull;
            if (pct > 100ull) pct = 100ull;
            if (elapsed >= 1000000000ull) {
                __atomic_store_n(&gGpuBusyWindowStartNs, nowNs, __ATOMIC_RELAXED);
                __atomic_store_n(&gGpuBusyWindowNs, 0ull, __ATOMIC_RELAXED);
            }
            *outUtilPct = static_cast<uint32_t>(pct);
        }
    }
}

bool n1c_read_pid_busy(int32_t pid, uint64_t *outBusyNs) {
    if (!outBusyNs || pid <= 0) return false;
    const uint64_t nowNs = n1c_now_ns();
    account_retired_gfx(gfx_seq_read(), nowNs);
    account_retired_kcq(kcq_seq_read(), nowNs);

    uint64_t sum = 0ull;
    bool found = false;
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        Session *s = gSlot[i];
        if (!s || !s->open) continue;
        if (s->ownerPid == pid) {
            sum += __atomic_load_n(&s->accumulatedGpuTimeNs, __ATOMIC_RELAXED);
            found = true;
        }
    }
    *outBusyNs = sum;
    return found;
}

// ---- IRQ wait primitives ---------------------------------------------------
bool n1c_irq_wait_enabled(const BringupContext *ctx) {
    uint32_t v = __atomic_load_n(&gIrqWaitLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-irq-wait", &arg, sizeof(arg));
        v = rdna4native::irqwait::latch_value(present, arg);
        __atomic_store_n(&gIrqWaitLatch, v, __ATOMIC_RELEASE);
    }
    if (!ctx) return false;
    return rdna4native::irqwait::active(ctx->wantInterrupts, ctx->ih.enabled,
                                        ctx->ih.enable_cpu_intr,
                                        rdna4native::irqwait::latch_is_on(v));
}

uint64_t n1c_irq_epoch() {
    return __atomic_load_n(&gIrqEpoch, __ATOMIC_ACQUIRE);
}

void n1c_irq_notify() {
    const uint64_t nowNs = n1c_now_ns();
    account_retired_gfx(gfx_seq_read(), nowNs);
    account_retired_kcq(kcq_seq_read(), nowNs);
    gSdmaUserRings.pollWbProgress();

    __atomic_fetch_add(&gIrqEpoch, 1ull, __ATOMIC_RELEASE);
    if (gWaitLock) {
        IOLockLock(gWaitLock);
        n1c_session_seqno_publish_all_irq_locked();
        IOLockWakeup(gWaitLock, const_cast<uint64_t *>(&gIrqEpoch), /*oneThread=*/false);
        IOLockUnlock(gWaitLock);
    }
    // Never run timeline SW-queue dispatch synchronously under gRingLock/gKcqRingLock or on
    // irqWorkLoop; schedule the async thread_call worker instead.
    gTimelineMgr.notifyProgressAsync();
}

void n1c_irq_relax(bool irqOn, uint64_t elapsedNs, uint64_t remainingNs, uint64_t epoch) {
    const auto step = rdna4native::irqwait::next_step(irqOn, elapsedNs, remainingNs);
    if (step.action == rdna4native::irqwait::kActDelay1us) {
        IODelay(1);
        return;
    }
    if (step.action == rdna4native::irqwait::kActSleep1ms || !gWaitLock) {
        IOSleep(1);
        return;
    }
    IOLockLock(gWaitLock);
    if (rdna4native::irqwait::should_sleep_for_epoch(epoch, n1c_irq_epoch())) {
        AbsoluteTime deadline {};
        clock_interval_to_deadline(static_cast<uint32_t>(step.sleepNs), kNanosecondScale, &deadline);
        (void)IOLockSleepDeadline(gWaitLock, const_cast<uint64_t *>(&gIrqEpoch),
                                  deadline, THREAD_ABORTSAFE);
    }
    IOLockUnlock(gWaitLock);
}

bool n1c_rings_busy() {
    if (!gCtx) return false;
    const bool gfxBusy = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE) > gfx_seq_read();
    const bool kcqBusy = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE) > kcq_seq_read();
    const bool vcnBusy = gCtx->vcn.userEmitted != gCtx->vcn.userRetired;
    return gfxBusy || kcqBusy || vcnBusy;
}

// ---- Low-level GFX ring write & submit -------------------------------------
IOReturn ring_put_locked(const uint32_t *dw, uint32_t n) {
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited || !dw || n == 0u || n > 512u) return kIOReturnNotReady;
    ScopedGfxOffGuard gfxGuard(*gCtx->dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    auto &cp = gCtx->cp;
    const uint32_t rptr = cp.rptr_cpu ? *cp.rptr_cpu : 0u;
    const uint32_t freeDw = ring_free64(rptr, cp.wptr, cp.ring_ptr_mask);
    if (!ring_has_space(freeDw, n)) return kIOReturnBusy;

    if (n1c_irq_wait_enabled(gCtx) && rdna4native::irqwait::has_trailing_release_mem(dw, n)) {
        if (n > 8u) (void)cp_ring_write(cp, dw, n - 8u);
        uint32_t tail[8];
        memcpy(tail, dw + (n - 8u), sizeof(tail));
        tail[2] = rdna4native::irqwait::dw2_with_eop_int(tail[2]);
        (void)cp_ring_write(cp, tail, 8u);
    } else {
        (void)cp_ring_write(cp, dw, n);
    }
    return cp_kick_doorbell(*gCtx->dev, cp);
}

IOReturn ring_submit_timeline(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                              uint32_t nIbs, bool hasFence, uint64_t fenceAddr,
                              const timeline::GpuTimelineOp *waits, uint32_t nWaits,
                              const timeline::GpuTimelineOp *sigs, uint32_t nSigs,
                              uint64_t *outSeq) {
    if (!s || !outSeq || !gCtx || !gCtx->dev || !gCtx->cp.inited) return kIOReturnNotReady;
    if (nIbs == 0u || nIbs > RDNA4N_MAX_IBS || !vmid_ok(vmid)) return kIOReturnBadArgument;
    if (nWaits > RDNA4N_TIMELINE_MAX_DEPS || nSigs > RDNA4N_TIMELINE_MAX_DEPS) return kIOReturnBadArgument;
    if ((nWaits > 0u && !waits) || (nSigs > 0u && !sigs)) return kIOReturnBadArgument;

    uint32_t pkt[448];
    const uint64_t seqAddr = gCtx->cp.wb_bus + kWbOffsetNativeSeq;
    if ((seqAddr & 7ull) != 0ull) return kIOReturnBadArgument;
    if (hasFence && (fenceAddr & 7ull) != 0ull) return kIOReturnBadArgument;

    ScopedLock rl(gRingLock);
    if (__atomic_load_n(&s->faulted, __ATOMIC_ACQUIRE) || __atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE)) {
        return kIOReturnAborted;
    }
    const uint64_t retired = gfx_seq_read();
    const uint64_t nowNs = n1c_now_ns();
    const uint64_t nextSeq = __atomic_load_n(&gGfxEmitted, __ATOMIC_RELAXED) + 1ull;

    uint32_t k = 0u;
    // 1. CONTEXT_CONTROL
    pkt[k++] = cp_p3(kP3_CONTEXT_CONTROL, 1u);
    pkt[k++] = 0x80000000u;
    pkt[k++] = 0u;

    // 2. Bounded-DAG GPU WAIT_REG_MEM64 (only for already-submitted in-flight GPU signals!)
    for (uint32_t i = 0u; i < nWaits; ++i) {
        if (k + GARNET_PM4_WAIT_REG_MEM64_DW > 448u) return kIOReturnBadArgument;
        const uint32_t wn = garnet_pm4_wait_reg_mem64(pkt + k, waits[i].wb_gpu_addr, waits[i].value);
        if (wn == 0u) return kIOReturnBadArgument;
        k += wn;
    }

    // 3. INDIRECT_BUFFER per IB
    for (uint32_t i = 0u; i < nIbs; ++i) {
        if (k + 4u > 448u) return kIOReturnBadArgument;
        pkt[k++] = cp_p3(kP3_INDIRECT_BUFFER, 2u);
        pkt[k++] = static_cast<uint32_t>(ibVa[i] & 0xFFFFFFFFull);
        pkt[k++] = static_cast<uint32_t>(ibVa[i] >> 32);
        pkt[k++] = (ibBytes[i] >> 2) | (vmid << 24);
    }

    // 4. Optional user fence
    if (hasFence) {
        if (k + GARNET_PM4_RELEASE_MEM64_DW > 448u) return kIOReturnBadArgument;
        k += garnet_pm4_release_mem64(pkt + k, fenceAddr, nextSeq, false);
    }

    // 5. GPU timeline RELEASE_MEM writes (before trailing kernel seqno + EOP IRQ)
    for (uint32_t i = 0u; i < nSigs; ++i) {
        if (k + GARNET_PM4_RELEASE_MEM64_DW > 448u) return kIOReturnBadArgument;
        const uint32_t sn = garnet_pm4_release_mem64(pkt + k, sigs[i].wb_gpu_addr, sigs[i].value, false);
        if (sn == 0u) return kIOReturnBadArgument;
        k += sn;
    }

    // 6. Kernel seqno RELEASE_MEM (ring_put_locked enables EOP IRQ when irq_wait is active)
    if (k + GARNET_PM4_RELEASE_MEM64_DW > 448u) return kIOReturnBadArgument;
    k += garnet_pm4_release_mem64(pkt + k, seqAddr, nextSeq, false);

    const IOReturn prc = ring_put_locked(pkt, k);
    if (prc != kIOReturnSuccess) return prc;

    __atomic_store_n(&gGfxEmitted, nextSeq, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gGfxSubmitCount, 1ull, __ATOMIC_RELAXED);
    rdna4native::g2::owner_note(gOwners, nextSeq, static_cast<uint8_t>(s->slot), s->id,
                                0ull, static_cast<uint8_t>(vmid), nowNs);
    ring_note_submit_stamp(nextSeq, s->slot, nowNs);
    if (!s->ws) {
        ScopedLock vl(gVmidLock);
        gVmidPool.noteSubmit(vmid, rdna4vmid::kDomainGfx, nextSeq);
    }
    {
        ScopedLock hl(gHangLock);
        hang_kick(gHang, retired, nextSeq - 1ull, nowNs);
    }

    uint64_t nowAbs = 0ull;
    clock_get_uptime(&nowAbs);
    n1c_note_session_submit(s->slot, s->id, nowAbs);
    s->lastGfxSeq = nextSeq;
    n1c_session_seqno_publish_locked(s);
    *outSeq = nextSeq;
    return kIOReturnSuccess;
}

IOReturn ring_submit(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                     uint32_t nIbs, bool hasFence, uint64_t fenceAddr, uint64_t *outSeq) {
    return ring_submit_timeline(s, vmid, ibVa, ibBytes, nIbs, hasFence, fenceAddr,
                                nullptr, 0u, nullptr, 0u, outSeq);
}

IOReturn ring_submit_kernel(uint32_t vmid, uint64_t ibVa, uint32_t ibBytes, uint64_t *outSeq) {
    if (!outSeq || !gCtx || !gCtx->dev || !gCtx->cp.inited) return kIOReturnNotReady;
    uint32_t pkt[64];
    const uint64_t seqAddr = gCtx->cp.wb_bus + kWbOffsetNativeSeq;

    ScopedLock rl(gRingLock);
    const uint64_t retired = gfx_seq_read();
    const uint64_t nowNs = n1c_now_ns();
    const uint64_t nextSeq = __atomic_load_n(&gGfxEmitted, __ATOMIC_RELAXED) + 1ull;

    const uint32_t n = build_submit(pkt, 64u, &ibVa, &ibBytes, 1u, vmid,
                                    false, 0ull, seqAddr, nextSeq);
    if (n == 0u) return kIOReturnBadArgument;

    const IOReturn prc = ring_put_locked(pkt, n);
    if (prc != kIOReturnSuccess) return prc;

    __atomic_store_n(&gGfxEmitted, nextSeq, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gGfxSubmitCount, 1ull, __ATOMIC_RELAXED);
    {
        ScopedLock vl(gVmidLock);
        gVmidPool.noteSubmit(vmid, rdna4vmid::kDomainGfx, nextSeq);
    }
    {
        ScopedLock hl(gHangLock);
        hang_kick(gHang, retired, nextSeq - 1ull, nowNs);
    }
    *outSeq = nextSeq;
    return kIOReturnSuccess;
}

IOReturn wait_gfx_seq(uint64_t target, uint64_t timeoutNs, uint64_t *outRetired,
                      const bool *abortFlag) {
    const uint64_t startNs = n1c_now_ns();
    const uint64_t capNs = wait_timeout_ns(timeoutNs);
    const bool irqOn = n1c_irq_wait_enabled(gCtx);

    for (;;) {
        const uint64_t epoch = n1c_irq_epoch();
        const uint64_t retired = gfx_seq_read();
        if (outRetired) *outRetired = retired;
        const uint64_t nowNs = n1c_now_ns();
        account_retired_gfx(retired, nowNs);

        if (retired >= target) {
            ScopedLock hl(gHangLock);
            hang_note(gHang, retired, __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE), nowNs);
            return kIOReturnSuccess;
        }
        if (n1c_hung()) return kIOReturnAborted;
        if (abortFlag && __atomic_load_n(abortFlag, __ATOMIC_ACQUIRE)) return kIOReturnAborted;

        const uint64_t elapsed = (nowNs >= startNs) ? (nowNs - startNs) : 0ull;
        if (elapsed >= capNs) {
            if (capNs >= kHangNs) {
                return hang_from_wait(0u, kMaxSessions, 0u, "gfx-wait-timeout");
            }
            return kIOReturnTimeout;
        }
        n1c_irq_relax(irqOn, elapsed, capNs - elapsed, epoch);
    }
}

IOReturn own_wait(Session *s, uint64_t timeoutNs) {
    if (!s) return kIOReturnBadArgument;
    if (s->lastGfxSeq > gfx_seq_read()) {
        uint64_t r = 0ull;
        const IOReturn rc = wait_gfx_seq(s->lastGfxSeq, timeoutNs, &r);
        if (rc != kIOReturnSuccess) return rc;
    }
    if (s->lastKcqSeq > kcq_seq_read()) {
        uint64_t r = 0ull;
        const IOReturn rc = kcq_wait(s->lastKcqSeq, timeoutNs, &r);
        if (rc != kIOReturnSuccess) return rc;
    }
    if (s->lastSdmaSeq != 0ull && gCtx && gCtx->dev &&
        !gSdmaUserRings.isSeqRetired(s->lastSdmaSeq)) {
        const uint64_t timeoutUs = (timeoutNs + 999ull) / 1000ull;
        bool busy = false;
        const IOReturn rc = gSdmaUserRings.waitSeq(
            *gCtx->dev, garnet_seq_make_sdma(s->lastSdmaSeq), timeoutUs, &busy, nullptr, nullptr);
        if (rc != kIOReturnSuccess) return rc;
        if (busy) return kIOReturnTimeout;
    }
    return kIOReturnSuccess;
}

// ---- User-fence address resolution -----------------------------------------
static IOReturn resolve_fence_locked(Session *s, uint32_t handle, uint32_t offset, uint64_t *outAddr) {
    if (!s || !outAddr || handle == 0u || handle >= RDNA4N_MAX_BOS || !s->boUsed[handle]) {
        return kIOReturnNotFound;
    }
    const Bo &b = s->bo[handle];
    if (!cs_fence_in_bo(offset, b.size)) return kIOReturnBadArgument;
    if (b.kind == kBoVis || b.kind == kBoHi) {
        *outAddr = fence_addr_vram(b.mc, offset);
        return kIOReturnSuccess;
    }
    if (b.kind == kBoGtt && b.hpages != nullptr && s->fWindowMc != 0ull && gCtx && gCtx->dev) {
        const uint32_t pageIdx = offset >> kPageShift;
        if (pageIdx >= b.pageCount) return kIOReturnBadArgument;
        bool isNew = false;
        const int slot = fence_slot_pick(s->fSlots, RDNA4N_FENCE_SLOTS, handle, pageIdx, &isNew);
        if (slot < 0) return kIOReturnNoResources;
        const uint64_t slotMc = s->fWindowMc + static_cast<uint64_t>(slot) * kPage;
        if (isNew) {
            const IOReturn prc = gart_write_pte(slotMc, b.hpages[pageIdx]);
            if (prc != kIOReturnSuccess) return prc;
            s->fSlots[slot] = FenceSlot{ handle, pageIdx, 1u };
        }
        *outAddr = fence_addr_gtt(s->fWindowMc, static_cast<uint32_t>(slot), offset);
        return kIOReturnSuccess;
    }
    return kIOReturnNotPermitted;
}

// ---- Unified n1c_submit (GFX / Compute KCQ / VCN 5.0) ----------------------
IOReturn n1c_submit(const N1cRef &ref, const void *inBuf, uint32_t inBytes, uint64_t *seqOut) {
    if (!seqOut) return kIOReturnBadArgument;
    *seqOut = 0ull;

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    const bool allowCompute = n1c_async_compute_on();
    const bool allowVcn = (gCtx != nullptr) && (vcn5::submit_mask(*gCtx) != 0u);
    CsView v {};
    const uint32_t prc = cs_parse(inBuf, inBytes, &v, allowCompute, allowVcn);
    if (prc != kOk) return static_cast<IOReturn>(prc);

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return gateRc != kIOReturnSuccess ? gateRc : kIOReturnNotReady;
    }
    if (!id_live(s->ctxUsed, RDNA4N_MAX_CTX, v.ctx)) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }

    // G5 WindowServer-priority credit scheduler for non-WS apps.
    const uint64_t nowNs = n1c_now_ns();
    if (s->ws) {
        g5_note_ws_submit(nowNs);
    } else if (s->isApp && g5_on() && !g5_credit_check(s, nowNs)) {
        IOLockUnlock(s->lock);
        return kIOReturnBusy;
    }

    // Validate every IB VA against the session's VA table (using 4-entry MRU cache).
    uint64_t ibVa[RDNA4N_MAX_IBS] {};
    uint32_t ibBytes[RDNA4N_MAX_IBS] {};
    for (uint32_t i = 0u; i < v.nIbs; ++i) {
        cs_ib(inBuf, i, &ibVa[i], &ibBytes[i]);
        const uint64_t stripped = va_strip(ibVa[i]);
        if (!session_exec_covered_mru(s, stripped, ibBytes[i])) {
            IOLockUnlock(s->lock);
            return kIOReturnNotPermitted;
        }
    }

    // Note idle-DPM activity and VCN-decoupled compute-power boost (v0.2.1 contract!).
    smu_idle_dpm_note_activity();
    const bool videoSession = (s->emittedVcn != 0ull);
    if (rdna4cpw::should_note_compute_submit(v.ipType, s->ws, videoSession)) {
        compute_power_note_kcq_submit(v.ipType == RDNA4N_HW_IP_COMPUTE);
    }

    if (v.ipType == RDNA4N_HW_IP_VCN_UNIFIED) {
        if (v.nIbs != 1u || (v.flags & RDNA4N_CS_HAS_FENCE) != 0u) {
            IOLockUnlock(s->lock);
            return kIOReturnBadArgument;
        }
        const volatile uint32_t *hostIbWords = nullptr;
        const uint64_t ibStripped = va_strip(ibVa[0]);
        const int vaIdx = (s->maps && s->vaOrder)
                              ? va_idx_find_covering(s->maps, s->vaOrder, s->vaCount, ibStripped)
                              : -1;
        if (vaIdx >= 0) {
            const VaEnt &ve = s->maps[vaIdx];
            if (ibStripped >= ve.start && ibBytes[0] <= ve.size &&
                (ibStripped - ve.start) <= ve.size - ibBytes[0]) {
                const uint32_t h = ve.handle;
                const uint64_t offInBo = ve.off + (ibStripped - ve.start);
                if (h > 0u && h < RDNA4N_MAX_BOS && s->boUsed[h] &&
                    range_in_bo(offInBo, ibBytes[0], s->bo[h].size) && (offInBo & 3ull) == 0ull) {
                    const Bo &bo = s->bo[h];
                    if (bo.kind == kBoGtt && bo.gmd != nullptr) {
                        hostIbWords = reinterpret_cast<const volatile uint32_t *>(
                            static_cast<const uint8_t *>(bo.gmd->getBytesNoCopy()) + offInBo);
                    } else if (bo.kind == kBoVis && gCtx && gCtx->dev && gCtx->dev->bar0 != nullptr &&
                               bo.mc >= gCtx->gmc.vram_start) {
                        const uint64_t bar0Off = (bo.mc - gCtx->gmc.vram_start) + offInBo;
                        if (bar0_range_ok(*gCtx->dev, bar0Off, ibBytes[0])) {
                            hostIbWords = reinterpret_cast<const volatile uint32_t *>(gCtx->dev->bar0 + bar0Off);
                        }
                    }
                }
            }
        }
        vcn5::UserIb uib { ibVa[0], ibBytes[0] >> 2 };
        vcn5::BatchUsage usage {};
        usage.engines = (1u << 2);
        uint64_t vcnSeq = 0ull;
        const kern_return_t vkr = vcn5::submit_user(
            *gCtx, reinterpret_cast<uintptr_t>(s), s->appKey, s->rootPa, s->tlbSeq,
            uib, usage, s->vcnInstMask, vcnSeq, s->vcnFaultSeq, s->slot, s->id, hostIbWords);
        if (vkr == kIOReturnSuccess) {
            ++s->emittedVcn;
            s->lastVcnSeq = seq_with_vcn(vcnSeq);
            *seqOut = s->lastVcnSeq;
        }
        IOLockUnlock(s->lock);
        return vkr;
    }

    uint32_t vmid = 0u;
    const IOReturn brc = vmid_bind_for_submit(s, &vmid);
    if (brc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return brc;
    }

    bool hasFence = (v.flags & RDNA4N_CS_HAS_FENCE) != 0u;
    uint64_t fenceAddr = 0ull;
    if (hasFence) {
        const IOReturn frc = resolve_fence_locked(s, v.fenceHandle, v.fenceOffset, &fenceAddr);
        if (frc != kIOReturnSuccess) {
            vmid_end_submit(s, vmid);
            IOLockUnlock(s->lock);
            return frc;
        }
    }

    uint64_t emittedSeq = 0ull;
    IOReturn src = kIOReturnSuccess;
    if (v.ipType == RDNA4N_HW_IP_COMPUTE) {
        src = kcq_submit(s, vmid, ibVa, ibBytes, v.nIbs, hasFence, fenceAddr, &emittedSeq);
    } else {
        src = ring_submit(s, vmid, ibVa, ibBytes, v.nIbs, hasFence, fenceAddr, &emittedSeq);
    }
    // Release the VMID in-flight pin after noteSubmit() has recorded the fence (or on failure).
    vmid_end_submit(s, vmid);

    if (src == kIOReturnSuccess) {
        *seqOut = emittedSeq;
    }
    IOLockUnlock(s->lock);
    return src;
}

kern_return_t n1c_dispatch_timeline_hw_job(void *,
                                           const timeline::TimelineHardwareSubmit &job,
                                           uint64_t *outSeqno) {
    if (!outSeqno || job.num_ibs == 0u || job.num_ibs > RDNA4N_MAX_IBS) return kIOReturnBadArgument;
    *outSeqno = 0ull;

    const bool allowCompute = n1c_async_compute_on();
    const uint32_t acceptedIbFlags =
        RDNA4N_IB_FLAG_PREAMBLE | RDNA4N_IB_FLAG_PREEMPT | RDNA4N_IB_FLAG_TC_WB_NOT_INVALIDATE;
    const uint32_t unsupportedIbFlags = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 6);

    uint32_t batchIp = 0xFFFFFFFFu;
    uint64_t ibVa[RDNA4N_MAX_IBS] {};
    uint32_t ibBytes[RDNA4N_MAX_IBS] {};
    for (uint32_t i = 0u; i < job.num_ibs; ++i) {
        const auto &rec = job.ibs[i];
        if (rec._pad != 0u) return kIOReturnBadArgument;
        if ((rec.flags & unsupportedIbFlags) != 0u) return kIOReturnUnsupported;
        if ((rec.flags & ~acceptedIbFlags) != 0u) return kIOReturnBadArgument;
        if (rec.ib_bytes == 0u || (rec.ib_bytes & 3u) != 0u || (rec.ib_bytes >> 2) > 0xFFFFFu) {
            return kIOReturnBadArgument;
        }
        if (!va_is_canonical(rec.va_start) || (rec.va_start & 3ull) != 0ull) return kIOReturnBadArgument;
        if (rec.ip_instance != 0u || rec.ring != 0u) return kIOReturnBadArgument;
        const bool ipOk = (rec.ip_type == RDNA4N_HW_IP_GFX) ||
                          (allowCompute && rec.ip_type == RDNA4N_HW_IP_COMPUTE);
        if (!ipOk) return kIOReturnBadArgument;
        if (batchIp == 0xFFFFFFFFu) batchIp = rec.ip_type;
        else if (rec.ip_type != batchIp) return kIOReturnBadArgument;
        ibVa[i]    = rec.va_start;
        ibBytes[i] = rec.ib_bytes;
    }

    N1cRef ref {};
    ref.slot = static_cast<uint32_t>(job.session_token >> 32);
    ref.id   = static_cast<uint32_t>(job.session_token & 0xFFFFFFFFull);
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return gateRc != kIOReturnSuccess ? gateRc : kIOReturnNotReady;
    }
    if (!id_live(s->ctxUsed, RDNA4N_MAX_CTX, job.ctx_id)) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    for (uint32_t i = 0u; i < job.num_ibs; ++i) {
        if (!session_exec_covered_mru(s, va_strip(ibVa[i]), ibBytes[i])) {
            IOLockUnlock(s->lock);
            return kIOReturnNotPermitted;
        }
    }

    smu_idle_dpm_note_activity();
    const bool videoSession = (s->emittedVcn != 0ull);
    if (rdna4cpw::should_note_compute_submit(batchIp, s->ws, videoSession)) {
        compute_power_note_kcq_submit(batchIp == RDNA4N_HW_IP_COMPUTE);
    }

    uint32_t vmid = 0u;
    const IOReturn brc = vmid_bind_for_submit(s, &vmid);
    if (brc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return brc;
    }

    const bool hasFence = (job.flags & RDNA4N_CS_HAS_FENCE) != 0u;
    uint64_t fenceAddr = 0ull;
    if (hasFence) {
        const IOReturn frc = resolve_fence_locked(s, job.fence_handle, job.fence_offset, &fenceAddr);
        if (frc != kIOReturnSuccess) {
            vmid_end_submit(s, vmid);
            IOLockUnlock(s->lock);
            return frc;
        }
    }

    uint64_t emittedSeq = 0ull;
    IOReturn src = kIOReturnSuccess;
    if (batchIp == RDNA4N_HW_IP_COMPUTE) {
        src = kcq_submit_timeline(s, vmid, ibVa, ibBytes, job.num_ibs,
                                  hasFence, fenceAddr,
                                  job.gpu_waits, job.num_gpu_waits,
                                  job.gpu_signals, job.num_gpu_sigs,
                                  &emittedSeq);
    } else {
        src = ring_submit_timeline(s, vmid, ibVa, ibBytes, job.num_ibs,
                                   hasFence, fenceAddr,
                                   job.gpu_waits, job.num_gpu_waits,
                                   job.gpu_signals, job.num_gpu_sigs,
                                   &emittedSeq);
    }
    vmid_end_submit(s, vmid);

    if (src == kIOReturnSuccess) {
        *outSeqno = emittedSeq;
    }
    IOLockUnlock(s->lock);
    return src;
}

// ---- Unified n1c_wait (GFX / Compute KCQ / VCN 5.0) ------------------------
// Wire contract (RDNA4N_SEL_WAITSEQ):
//   out[0] = still_busy (0 = completed, 1 = still in flight after slice timeout)
//   out[1] = retired seqno (ring-tagged)
//   out[2] = emitted seqno (ring-tagged)
// Non-hang slice timeouts return kIOReturnSuccess with out[0] = 1 so callers
// can loop; kIOReturnTimeout / kIOReturnAborted are reserved for genuine hangs
// or poisoned sessions.
IOReturn n1c_wait(const N1cRef &ref, uint64_t targetSeq, uint64_t timeoutNs, uint64_t out[3]) {
    if (!out || !seq_tags_valid(targetSeq)) return kIOReturnBadArgument;
    out[0] = out[1] = out[2] = 0ull;

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (__atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&s->faulted, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(s->lock);
        return kIOReturnAborted;
    }
    const bool *faultFlag = &s->faulted;

    if (seq_is_vcn(targetSeq)) {
        if (!gCtx) { IOLockUnlock(s->lock); return kIOReturnNotReady; }
        const uint64_t raw = seq_raw(targetSeq);
        const uint64_t faultCopy = s->vcnFaultSeq;
        IOLockUnlock(s->lock);
        uint64_t vout[3] {};
        const kern_return_t vkr = vcn5::wait_user(*gCtx, raw, faultCopy, wait_timeout_ns(timeoutNs), vout);
        out[0] = vout[0];
        out[1] = vout[1];
        out[2] = vout[2];
        return vkr;
    }

    if (seq_is_compute(targetSeq)) {
        const uint64_t emitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        const uint64_t raw = seq_raw(targetSeq);
        if (raw > emitted) { IOLockUnlock(s->lock); return kIOReturnBadArgument; }
        IOLockUnlock(s->lock);

        uint64_t retired = 0ull;
        const IOReturn rc = kcq_wait(raw, timeoutNs, &retired, faultFlag);
        if (rc == kIOReturnSuccess) {
            const uint64_t curEmitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
            out[0] = 0ull;
            out[1] = seq_with_ring(retired, true);
            out[2] = seq_with_ring(curEmitted, true);
            return kIOReturnSuccess;
        }
        if (rc == kIOReturnTimeout) {
            const IOReturn hrc = hang_poll();
            if (hrc != kIOReturnSuccess) return hrc;
            Session *checkS = session_acquire(ref);
            if (!checkS) return kIOReturnNotReady;
            const bool poisoned = checkS->poisoned || checkS->faulted;
            IOLockUnlock(checkS->lock);
            if (poisoned || n1c_hung()) return kIOReturnAborted;

            const uint64_t curEmitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
            const uint64_t curRetired = kcq_seq_read();
            out[0] = (raw == 0ull || curRetired >= raw) ? 0ull : 1ull;
            out[1] = seq_with_ring(curRetired, true);
            out[2] = seq_with_ring(curEmitted, true);
            return kIOReturnSuccess;
        }
        return rc;
    }

    const uint64_t emitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    uint64_t resolved = 0ull;
    if (targetSeq == RDNA4N_SEQ_LAST) {
        resolved = (s->lastGfxSeq <= emitted) ? s->lastGfxSeq : emitted;
    } else {
        const uint32_t wchk = wait_resolve(targetSeq, emitted, &resolved);
        if (wchk != kOk) {
            IOLockUnlock(s->lock);
            return static_cast<IOReturn>(wchk);
        }
    }
    IOLockUnlock(s->lock);

    uint64_t retired = 0ull;
    const IOReturn rc = wait_gfx_seq(resolved, timeoutNs, &retired, faultFlag);
    if (rc == kIOReturnSuccess) {
        const uint64_t curEmitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        out[0] = 0ull;
        out[1] = retired;
        out[2] = curEmitted;
        return kIOReturnSuccess;
    }
    if (rc == kIOReturnTimeout) {
        const IOReturn hrc = hang_poll();
        if (hrc != kIOReturnSuccess) return hrc;
        Session *checkS = session_acquire(ref);
        if (!checkS) return kIOReturnNotReady;
        const bool poisoned = checkS->poisoned || checkS->faulted;
        IOLockUnlock(checkS->lock);
        if (poisoned || n1c_hung()) return kIOReturnAborted;

        const uint64_t curEmitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        const uint64_t curRetired = gfx_seq_read();
        out[0] = (resolved == 0ull || curRetired >= resolved) ? 0ull : 1ull;
        out[1] = curRetired;
        out[2] = curEmitted;
        return kIOReturnSuccess;
    }
    return rc;
}

} // namespace amdgpu
