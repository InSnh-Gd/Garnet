// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
#ifndef GARNET_DALSHIM_IOKIT_IOLIB_H
#define GARNET_DALSHIM_IOKIT_IOLIB_H

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "IOLocks.h"
#include "IOReturn.h"

extern "C" void dalshim_sleep(unsigned duration_ms);

inline void IOSleep(unsigned duration_ms) { dalshim_sleep(duration_ms); }

inline void *IOMalloc(std::size_t bytes) { return std::malloc(bytes); }

inline void IOFree(void *ptr, std::size_t bytes) {
    (void)bytes;
    std::free(ptr);
}

inline void IOLog(const char *fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    va_end(args);
    (void)fmt;
}

#endif
