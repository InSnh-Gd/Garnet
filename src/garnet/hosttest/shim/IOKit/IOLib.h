/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet Contributors. */
/* Minimal POSIX host-test shim for <IOKit/IOLib.h>. */

#ifndef GARNET_HOSTTEST_IOKIT_IOLIB_H
#define GARNET_HOSTTEST_IOKIT_IOLIB_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void IOLog(const char *fmt, ...) {
    (void)fmt;
}

static inline void IODelay(unsigned int microseconds) {
    (void)microseconds;
}

static inline void IOSleep(unsigned int milliseconds) {
    (void)milliseconds;
}

static inline void *IOMalloc(size_t size) {
    return malloc(size);
}

static inline void IOFree(void *address, size_t size) {
    (void)size;
    free(address);
}

static inline void OSSynchronizeIO(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

#ifndef bzero
static inline void garnet_host_bzero(void *dst, size_t n) {
    if (dst && n > 0) memset(dst, 0, n);
}
#define bzero(p, n) garnet_host_bzero((p), (n))
#endif

#ifdef __cplusplus
}
#endif

#endif /* GARNET_HOSTTEST_IOKIT_IOLIB_H */
