// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_trace_ring.cpp: Always-on SMUIO Golden TSC calibrated 4 MiB on-demand
// GPU timeline trace ring. Never reads GC-domain RLC_REFCLK so GFXOFF is undisturbed.

#include "garnet_trace_ring.hpp"
#include "garnet_trace_ring_pure.h"
#include "garnet_timestamp_pure.h"
#include "amdgpu_init.h"
#include "amdgpu_ip.h"
#include "native_s1c.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <string.h>

namespace amdgpu {

namespace {

IOLock                *gTraceLock         { nullptr };
BringupContext        *gTraceCtx          { nullptr };
uint32_t               gTraceEnabled      { 0u };
volatile uint32_t      gTraceEmitInFlight { 0u };
trace_ring::RingState  gTraceRing         {};

void trace_drain_emitters() {
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if (__atomic_load_n(&gTraceEmitInFlight, __ATOMIC_ACQUIRE) == 0u) return;
        IOSleep(1);
    }
}

inline uint64_t trace_host_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

// Reads always-on SMUIO Golden TSC (100 MHz); never touches GC-domain RLC_REFCLK.
inline uint64_t trace_read_smuio_tsc() {
    BringupContext *ctx = __atomic_load_n(&gTraceCtx, __ATOMIC_ACQUIRE);
    if (!ctx || !ctx->dev || !ctx->dev->rmmio) return 0ull;
    const uint32_t smuioSeg1 = ctx->dev->ip_bases.smuio_seg1;
    const size_t rmmioBytes = static_cast<size_t>(ctx->dev->rmmio_size);
    const auto r = timestamp::read_gpu_timestamp_64(
        true, n1c_hung(), false, smuioSeg1, rmmioBytes,
        [&](uint32_t regDw) -> uint32_t { return ctx->dev->rmmio[regDw]; });
    return (r.status == timestamp::Status::Ok) ? r.ticks : 0ull;
}

void ensure_trace_lock() {
    if (__atomic_load_n(&gTraceLock, __ATOMIC_ACQUIRE) != nullptr) return;
    IOLock *lk = IOLockAlloc();
    if (!lk) return;
    if (!OSCompareAndSwapPtr(nullptr, lk, &gTraceLock)) {
        IOLockFree(lk);
    }
}

} // namespace

void trace_ring_init(BringupContext *ctx) {
    ensure_trace_lock();
    __atomic_store_n(&gTraceCtx, ctx, __ATOMIC_RELEASE);
}

void trace_ring_teardown() {
    ensure_trace_lock();
    IOLock *lk = __atomic_load_n(&gTraceLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    __atomic_store_n(&gTraceEnabled, 0u, __ATOMIC_RELEASE);
    trace_drain_emitters();
    rdna4n_trace_record *buf = gTraceRing.slots;
    gTraceRing.detach();
    if (lk) IOLockUnlock(lk);
    if (buf) IOFree(buf, trace_ring::kRingBytes);
}

void trace_ring_emit(uint32_t eventType, uint32_t engineId,
                     uint32_t sessionId, uint32_t pid,
                     uint64_t seqno, uint64_t arg0, uint64_t arg1,
                     uint32_t flags) {
    __atomic_fetch_add(&gTraceEmitInFlight, 1u, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&gTraceEnabled, __ATOMIC_ACQUIRE) != 0u) {
        rdna4n_trace_record rec {};
        rec.gpu_tsc_ticks = trace_read_smuio_tsc();
        rec.host_abs_ns   = trace_host_now_ns();
        rec.seqno         = seqno;
        rec.arg0          = arg0;
        rec.arg1          = arg1;
        rec.event_type    = eventType;
        rec.engine_id     = engineId;
        rec.session_id    = sessionId;
        rec.pid           = pid;
        rec.flags         = flags;
        (void)gTraceRing.push(rec);
    }
    __atomic_fetch_sub(&gTraceEmitInFlight, 1u, __ATOMIC_RELEASE);
}

IOReturn n1c_trace_ctrl(bool isAdmin, const rdna4n_trace_ctrl_in *in, rdna4n_trace_ctrl_out *out) {
    if (!isAdmin) return kIOReturnNotPrivileged;
    if (!in || !out) return kIOReturnBadArgument;
    bzero(out, sizeof(*out));
    ensure_trace_lock();
    IOLock *lk = __atomic_load_n(&gTraceLock, __ATOMIC_ACQUIRE);
    if (!lk) return kIOReturnNoMemory;

    IOLockLock(lk);
    switch (in->op) {
    case RDNA4N_TRACE_OP_ENABLE: {
        if (!gTraceRing.slots) {
            auto *buf = static_cast<rdna4n_trace_record *>(IOMalloc(trace_ring::kRingBytes));
            if (!buf) {
                IOLockUnlock(lk);
                return kIOReturnNoMemory;
            }
            bzero(buf, trace_ring::kRingBytes);
            trace_ring::DualClockAnchor anc {};
            anc.gpuTscTicks = trace_read_smuio_tsc();
            anc.hostAbsNs   = trace_host_now_ns();
            anc.tscHz       = RDNA4N_TRACE_TSC_HZ;
            gTraceRing.attach(buf, trace_ring::kRingEntries, anc);
        }
        __atomic_store_n(&gTraceEnabled, 1u, __ATOMIC_RELEASE);
        break;
    }
    case RDNA4N_TRACE_OP_DISABLE: {
        __atomic_store_n(&gTraceEnabled, 0u, __ATOMIC_RELEASE);
        trace_drain_emitters();
        rdna4n_trace_record *buf = gTraceRing.slots;
        gTraceRing.detach();
        IOLockUnlock(lk);
        if (buf) IOFree(buf, trace_ring::kRingBytes);
        out->enabled = 0u;
        out->ring_entries = 0u;
        out->tsc_hz = RDNA4N_TRACE_TSC_HZ;
        return kIOReturnSuccess;
    }
    case RDNA4N_TRACE_OP_RESET: {
        if (gTraceRing.slots) {
            trace_ring::DualClockAnchor anc {};
            anc.gpuTscTicks = trace_read_smuio_tsc();
            anc.hostAbsNs   = trace_host_now_ns();
            anc.tscHz       = RDNA4N_TRACE_TSC_HZ;
            gTraceRing.attach(gTraceRing.slots, trace_ring::kRingEntries, anc);
        }
        break;
    }
    case RDNA4N_TRACE_OP_STATUS:
        break;
    default:
        IOLockUnlock(lk);
        return kIOReturnBadArgument;
    }

    out->enabled        = __atomic_load_n(&gTraceEnabled, __ATOMIC_ACQUIRE);
    out->ring_entries   = gTraceRing.capacity;
    out->dropped_count  = gTraceRing.dropped_count();
    out->tsc_hz         = gTraceRing.anchor.tscHz ? gTraceRing.anchor.tscHz : RDNA4N_TRACE_TSC_HZ;
    out->anchor_gpu_tsc = gTraceRing.anchor.gpuTscTicks;
    out->anchor_host_ns = gTraceRing.anchor.hostAbsNs;
    IOLockUnlock(lk);
    return kIOReturnSuccess;
}

IOReturn n1c_trace_read(bool isAdmin, rdna4n_trace_read_out *out) {
    if (!isAdmin) return kIOReturnNotPrivileged;
    if (!out) return kIOReturnBadArgument;
    bzero(out, sizeof(*out));
    ensure_trace_lock();
    IOLock *lk = __atomic_load_n(&gTraceLock, __ATOMIC_ACQUIRE);
    if (!lk) return kIOReturnNotReady;

    IOLockLock(lk);
    if (!gTraceRing.slots) {
        IOLockUnlock(lk);
        return kIOReturnNotReady;
    }
    out->count          = gTraceRing.pop_batch(out->records, RDNA4N_TRACE_READ_MAX_RECS);
    out->dropped_count  = gTraceRing.dropped_count();
    out->anchor_gpu_tsc = gTraceRing.anchor.gpuTscTicks;
    out->anchor_host_ns = gTraceRing.anchor.hostAbsNs;
    IOLockUnlock(lk);
    return kIOReturnSuccess;
}

} // namespace amdgpu
