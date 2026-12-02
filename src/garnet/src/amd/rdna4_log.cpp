// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Spin-locked 2 MiB circular kernel diagnostic log ring.

#include "rdna4_log.h"

#include <stdarg.h>
#include <string.h>

#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <sys/systm.h>
#else
#include <stdio.h>
#endif

namespace amdgpu {

namespace {

#ifdef KERNEL
IOSimpleLock *gLogLock = nullptr;
uint8_t      *gLogBuf  = nullptr;
uint64_t      gWritePos = 0ull;
uint64_t      gConsumePos = 0ull;
uint64_t      gDropped = 0ull;

inline void ensure_log_ring() {
    if (__atomic_load_n(&gLogLock, __ATOMIC_ACQUIRE) == nullptr) {
        IOSimpleLock *lk = IOSimpleLockAlloc();
        if (lk && !OSCompareAndSwapPtr(nullptr, lk, &gLogLock)) {
            IOSimpleLockFree(lk);
        }
    }
    if (__atomic_load_n(&gLogBuf, __ATOMIC_ACQUIRE) == nullptr) {
        uint8_t *buf = static_cast<uint8_t *>(IOMalloc(kRdna4LogRingBytes));
        if (buf) {
            bzero(buf, kRdna4LogRingBytes);
            if (!OSCompareAndSwapPtr(nullptr, buf, &gLogBuf)) {
                IOFree(buf, kRdna4LogRingBytes);
            }
        }
    }
}
#endif

} // namespace

void rdna4_log_init() {
#ifdef KERNEL
    ensure_log_ring();
#endif
}

void rdna4_log_fini() {
#ifdef KERNEL
    IOSimpleLock *lk = __atomic_exchange_n(&gLogLock, static_cast<IOSimpleLock *>(nullptr), __ATOMIC_ACQ_REL);
    uint8_t *buf = __atomic_exchange_n(&gLogBuf, static_cast<uint8_t *>(nullptr), __ATOMIC_ACQ_REL);
    if (lk) IOSimpleLockFree(lk);
    if (buf) IOFree(buf, kRdna4LogRingBytes);
    gWritePos = 0ull;
    gConsumePos = 0ull;
    gDropped = 0ull;
#endif
}

void rdna4_log_reset() {
#ifdef KERNEL
    ensure_log_ring();
    IOSimpleLock *lk = __atomic_load_n(&gLogLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOSimpleLockLock(lk);
    gWritePos = 0ull;
    gConsumePos = 0ull;
    gDropped = 0ull;
    IOSimpleLockUnlock(lk);
#endif
}

void rdna4_logf(const char *fmt, ...) {
    if (!fmt) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(line, sizeof(line) - 2u, fmt, ap);
    va_end(ap);
    if (n <= 0) return;

    size_t len = static_cast<size_t>(n);
    if (len > sizeof(line) - 2u) len = sizeof(line) - 2u;
    if (line[len - 1u] != '\n') {
        line[len++] = '\n';
    }
    line[len] = '\0';

#ifdef KERNEL
    IOLog("%s", line);
    ensure_log_ring();
    IOSimpleLock *lk = __atomic_load_n(&gLogLock, __ATOMIC_ACQUIRE);
    uint8_t *buf = __atomic_load_n(&gLogBuf, __ATOMIC_ACQUIRE);
    if (!lk || !buf) return;

    IOSimpleLockLock(lk);
    const uint32_t mask = kRdna4LogRingBytes - 1u;
    const uint32_t pos = static_cast<uint32_t>(gWritePos & mask);
    const uint32_t first = (len <= (kRdna4LogRingBytes - pos)) ? static_cast<uint32_t>(len) : (kRdna4LogRingBytes - pos);
    memcpy(buf + pos, line, first);
    if (first < len) {
        memcpy(buf, line + first, len - first);
    }
    gWritePos += len;
    if (gWritePos - gConsumePos > kRdna4LogRingBytes) {
        const uint64_t newConsume = gWritePos - kRdna4LogRingBytes;
        gDropped += (newConsume - gConsumePos);
        gConsumePos = newConsume;
    }
    IOSimpleLockUnlock(lk);
#else
    (void)fwrite(line, 1u, len, stderr);
#endif
}

uint32_t rdna4_log_read(uint32_t offset, void *dst, uint32_t maxBytes,
                        uint64_t *outTotalWritten, uint64_t *outDropped) {
#ifdef KERNEL
    ensure_log_ring();
    IOSimpleLock *lk = __atomic_load_n(&gLogLock, __ATOMIC_ACQUIRE);
    uint8_t *buf = __atomic_load_n(&gLogBuf, __ATOMIC_ACQUIRE);
    if (!lk || !buf || !dst || maxBytes == 0u) {
        if (outTotalWritten) *outTotalWritten = 0ull;
        if (outDropped) *outDropped = 0ull;
        return 0u;
    }
    IOSimpleLockLock(lk);
    const uint64_t total = gWritePos;
    const uint64_t avail = (total > kRdna4LogRingBytes) ? kRdna4LogRingBytes : total;
    const uint64_t startAbs = total - avail;
    if (outTotalWritten) *outTotalWritten = total;
    if (outDropped) *outDropped = gDropped;
    if (offset >= avail) {
        IOSimpleLockUnlock(lk);
        return 0u;
    }
    uint32_t toCopy = static_cast<uint32_t>(avail - offset);
    if (toCopy > maxBytes) toCopy = maxBytes;
    const uint32_t mask = kRdna4LogRingBytes - 1u;
    const uint32_t srcOff = static_cast<uint32_t>((startAbs + offset) & mask);
    const uint32_t first = (toCopy <= (kRdna4LogRingBytes - srcOff)) ? toCopy : (kRdna4LogRingBytes - srcOff);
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

uint32_t rdna4_log_consume(void *dst, uint32_t maxBytes,
                           uint64_t *outRemaining, uint64_t *outDropped) {
#ifdef KERNEL
    ensure_log_ring();
    IOSimpleLock *lk = __atomic_load_n(&gLogLock, __ATOMIC_ACQUIRE);
    uint8_t *buf = __atomic_load_n(&gLogBuf, __ATOMIC_ACQUIRE);
    if (!lk || !buf || !dst || maxBytes == 0u) {
        if (outRemaining) *outRemaining = 0ull;
        if (outDropped) *outDropped = 0ull;
        return 0u;
    }
    IOSimpleLockLock(lk);
    const uint64_t avail = (gWritePos >= gConsumePos) ? (gWritePos - gConsumePos) : 0ull;
    uint32_t toCopy = (avail > maxBytes) ? maxBytes : static_cast<uint32_t>(avail);
    if (toCopy > 0u) {
        const uint32_t mask = kRdna4LogRingBytes - 1u;
        const uint32_t srcOff = static_cast<uint32_t>(gConsumePos & mask);
        const uint32_t first = (toCopy <= (kRdna4LogRingBytes - srcOff)) ? toCopy : (kRdna4LogRingBytes - srcOff);
        memcpy(dst, buf + srcOff, first);
        if (first < toCopy) {
            memcpy(static_cast<uint8_t *>(dst) + first, buf, toCopy - first);
        }
        gConsumePos += toCopy;
    }
    if (outRemaining) *outRemaining = (gWritePos >= gConsumePos) ? (gWritePos - gConsumePos) : 0ull;
    if (outDropped) *outDropped = gDropped;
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
