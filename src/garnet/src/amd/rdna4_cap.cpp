// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Spin-locked binary diagnostic capture ring ('N4CR').

#include "rdna4_cap.h"

#include <string.h>

#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#endif

namespace amdgpu {

namespace {

#ifdef KERNEL
IOSimpleLock *gCapLock       = nullptr;
uint8_t      *gCapBuf        = nullptr;
uint64_t      gCapWritePos   = 0ull;
uint64_t      gCapConsumePos = 0ull;
uint64_t      gCapDropped    = 0ull;

inline void ensure_cap_ring() {
    if (__atomic_load_n(&gCapLock, __ATOMIC_ACQUIRE) == nullptr) {
        IOSimpleLock *lk = IOSimpleLockAlloc();
        if (lk && !OSCompareAndSwapPtr(nullptr, lk, &gCapLock)) {
            IOSimpleLockFree(lk);
        }
    }
    if (__atomic_load_n(&gCapBuf, __ATOMIC_ACQUIRE) == nullptr) {
        uint8_t *buf = static_cast<uint8_t *>(IOMalloc(kRdna4CapRingBytes));
        if (buf) {
            bzero(buf, kRdna4CapRingBytes);
            if (!OSCompareAndSwapPtr(nullptr, buf, &gCapBuf)) {
                IOFree(buf, kRdna4CapRingBytes);
            }
        }
    }
}

inline uint64_t cap_now_ns() {
    uint64_t abs = 0ull, ns = 0ull;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns;
}

inline void ring_write_locked(const void *src, uint32_t len) {
    const uint32_t mask = kRdna4CapRingBytes - 1u;
    const uint32_t pos = static_cast<uint32_t>(gCapWritePos & mask);
    const uint32_t first = (len <= (kRdna4CapRingBytes - pos)) ? len : (kRdna4CapRingBytes - pos);
    memcpy(gCapBuf + pos, src, first);
    if (first < len) {
        memcpy(gCapBuf, static_cast<const uint8_t *>(src) + first, len - first);
    }
    gCapWritePos += len;
}
#endif

} // namespace

void rdna4_cap_init() {
#ifdef KERNEL
    ensure_cap_ring();
#endif
}

void rdna4_cap_fini() {
#ifdef KERNEL
    IOSimpleLock *lk = __atomic_exchange_n(&gCapLock, static_cast<IOSimpleLock *>(nullptr), __ATOMIC_ACQ_REL);
    uint8_t *buf = __atomic_exchange_n(&gCapBuf, static_cast<uint8_t *>(nullptr), __ATOMIC_ACQ_REL);
    if (lk) IOSimpleLockFree(lk);
    if (buf) IOFree(buf, kRdna4CapRingBytes);
    gCapWritePos = 0ull;
    gCapConsumePos = 0ull;
    gCapDropped = 0ull;
#endif
}

void rdna4_cap_reset() {
#ifdef KERNEL
    ensure_cap_ring();
    IOSimpleLock *lk = __atomic_load_n(&gCapLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOSimpleLockLock(lk);
    gCapWritePos = 0ull;
    gCapConsumePos = 0ull;
    gCapDropped = 0ull;
    IOSimpleLockUnlock(lk);
#endif
}

void rdna4_cap_emit(uint16_t type, const void *payload, uint16_t payloadBytes) {
#ifdef KERNEL
    ensure_cap_ring();
    IOSimpleLock *lk = __atomic_load_n(&gCapLock, __ATOMIC_ACQUIRE);
    uint8_t *buf = __atomic_load_n(&gCapBuf, __ATOMIC_ACQUIRE);
    if (!lk || !buf) return;
    if (payloadBytes > 0u && !payload) return;

    Rdna4CapRecordHeader hdr {};
    hdr.magic        = kRdna4CapMagic;
    hdr.type         = type;
    hdr.payloadBytes = payloadBytes;
    hdr.timestampNs  = cap_now_ns();

    const uint32_t totalRec = static_cast<uint32_t>(sizeof(hdr)) + payloadBytes;
    if (totalRec > kRdna4CapRingBytes) return;

    IOSimpleLockLock(lk);
    ring_write_locked(&hdr, static_cast<uint32_t>(sizeof(hdr)));
    if (payloadBytes > 0u) {
        ring_write_locked(payload, payloadBytes);
    }
    if (gCapWritePos - gCapConsumePos > kRdna4CapRingBytes) {
        const uint64_t nextConsume = gCapWritePos - kRdna4CapRingBytes;
        gCapDropped += (nextConsume - gCapConsumePos);
        gCapConsumePos = nextConsume;
    }
    IOSimpleLockUnlock(lk);
#else
    (void)type; (void)payload; (void)payloadBytes;
#endif
}

uint32_t rdna4_cap_read(uint32_t offset, void *dst, uint32_t maxBytes,
                        uint64_t *outTotalWritten, uint64_t *outDropped) {
#ifdef KERNEL
    ensure_cap_ring();
    IOSimpleLock *lk = __atomic_load_n(&gCapLock, __ATOMIC_ACQUIRE);
    uint8_t *buf = __atomic_load_n(&gCapBuf, __ATOMIC_ACQUIRE);
    if (!lk || !buf || !dst || maxBytes == 0u) {
        if (outTotalWritten) *outTotalWritten = 0ull;
        if (outDropped) *outDropped = 0ull;
        return 0u;
    }
    IOSimpleLockLock(lk);
    const uint64_t total = gCapWritePos;
    const uint64_t avail = (total > kRdna4CapRingBytes) ? kRdna4CapRingBytes : total;
    const uint64_t startAbs = total - avail;
    if (outTotalWritten) *outTotalWritten = total;
    if (outDropped) *outDropped = gCapDropped;
    if (offset >= avail) {
        IOSimpleLockUnlock(lk);
        return 0u;
    }
    uint32_t toCopy = static_cast<uint32_t>(avail - offset);
    if (toCopy > maxBytes) toCopy = maxBytes;
    const uint32_t mask = kRdna4CapRingBytes - 1u;
    const uint32_t srcOff = static_cast<uint32_t>((startAbs + offset) & mask);
    const uint32_t first = (toCopy <= (kRdna4CapRingBytes - srcOff)) ? toCopy : (kRdna4CapRingBytes - srcOff);
    memcpy(dst, buf + srcOff, first);
    if (first < toCopy) {
        memcpy(static_cast<uint8_t *>(dst) + first, buf, toCopy - first);
    }
    IOSimpleLockUnlock(lk);
    return toCopy;
#else
    (void)offset; (void)dst; (void)maxBytes;
    if (outTotalWritten) *outTotalWritten = 0ull;
    if (outDropped) *outDropped = 0ull;
    return 0u;
#endif
}

uint32_t rdna4_cap_consume(void *dst, uint32_t maxBytes,
                           uint64_t *outRemaining, uint64_t *outDropped) {
#ifdef KERNEL
    ensure_cap_ring();
    IOSimpleLock *lk = __atomic_load_n(&gCapLock, __ATOMIC_ACQUIRE);
    uint8_t *buf = __atomic_load_n(&gCapBuf, __ATOMIC_ACQUIRE);
    if (!lk || !buf || !dst || maxBytes == 0u) {
        if (outRemaining) *outRemaining = 0ull;
        if (outDropped) *outDropped = 0ull;
        return 0u;
    }
    IOSimpleLockLock(lk);
    const uint64_t avail = (gCapWritePos >= gCapConsumePos) ? (gCapWritePos - gCapConsumePos) : 0ull;
    uint32_t toCopy = (avail > maxBytes) ? maxBytes : static_cast<uint32_t>(avail);
    if (toCopy > 0u) {
        const uint32_t mask = kRdna4CapRingBytes - 1u;
        const uint32_t srcOff = static_cast<uint32_t>(gCapConsumePos & mask);
        const uint32_t first = (toCopy <= (kRdna4CapRingBytes - srcOff)) ? toCopy : (kRdna4CapRingBytes - srcOff);
        memcpy(dst, buf + srcOff, first);
        if (first < toCopy) {
            memcpy(static_cast<uint8_t *>(dst) + first, buf, toCopy - first);
        }
        gCapConsumePos += toCopy;
    }
    if (outRemaining) *outRemaining = (gCapWritePos >= gCapConsumePos) ? (gCapWritePos - gCapConsumePos) : 0ull;
    if (outDropped) *outDropped = gCapDropped;
    IOSimpleLockUnlock(lk);
    return toCopy;
#else
    (void)dst; (void)maxBytes;
    if (outRemaining) *outRemaining = 0ull;
    if (outDropped) *outDropped = 0ull;
    return 0u;
#endif
}

} // namespace amdgpu
